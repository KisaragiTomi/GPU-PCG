#include "CSCityFieldActor.h"

#include "Components/BoxComponent.h"
#include "CoreGlobals.h"
#include "CSCityBuildingActor.h"
#include "CSCityFacade.h"
#include "CSCityFieldBuildingBitmap.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityFieldGpu.h"
#include "CSCityFieldProps.h"
#include "CSCityGpuWrite.h"
#include "CSCityManualFacades.h"
#include "CSCityManualLots.h"
#include "CSCityStreetActor.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceCut.h"
#include "CSCityTerraceGpu.h"
#include "CSCityTerraceTiles.h"
#include "CSCityTerraceTilesGpu.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "DynamicMeshBuilder.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/IConsoleManager.h"
#include "Hash/xxhash.h"
#include "Materials/Material.h"
#include "Misc/App.h"
#include "Misc/ITransaction.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "MaterialDomain.h"
#include "Materials/MaterialRenderProxy.h"
#include "PrimitiveSceneProxy.h"
#include "RenderingThread.h"
#include "SceneManagement.h"
#include "SceneView.h"
#include "UObject/ObjectSaveContext.h"

FCSCityFieldPaintRequest ACSCityFieldActor::OnPaintRequest;

namespace
{
constexpr double CSCityField_CellCm = ACSCityFieldActor::CellCm;
constexpr double CSCityField_PageCm = 6400.0;
constexpr int32 CSCityField_PageCells = 16;
constexpr int32 CSCityField_PageBytes = CSCityField_PageCells * CSCityField_PageCells;
constexpr uint8 CSCityField_OverhangMask = 3;
constexpr uint8 CSCityField_CornerMask = 7 << 2;
constexpr double CSCityField_HeightStep = 50.0;

int32 CSCityField_Cell(double World)
{
	return FMath::FloorToInt32(World / CSCityField_CellCm);
}

// The cell's page and its place in the page.
FIntPoint CSCityField_Page(int32 CellX, int32 CellY)
{
	return FIntPoint(CellX >> 4, CellY >> 4);
}

int32 CSCityField_Index(int32 CellX, int32 CellY)
{
	return (CellY & 15) * CSCityField_PageCells + (CellX & 15);
}

// Terraces: 0.5 m cells, 128 to a page.
constexpr int32 CSCityField_TerracePageBytes = CSCity::TerracePageCells * CSCity::TerracePageCells;
constexpr double CSCityField_TerracePageCm = CSCity::TerracePageCells * CSCity::TerraceCellCm;

int32 CSCityField_TerraceCell(double World)
{
	return FMath::FloorToInt32(World / CSCity::TerraceCellCm);
}

FIntPoint CSCityField_TerracePage(int32 X, int32 Y)
{
	return FIntPoint(X >> 7, Y >> 7);
}

int32 CSCityField_TerraceIndex(int32 X, int32 Y)
{
	return (Y & 127) * CSCity::TerracePageCells + (X & 127);
}

TAutoConsoleVariable<int32> CVarCSCityTerraceSquareCorners(
	TEXT("CSCity.TerraceSquareCorners"),
	1,
	TEXT("1: the terraces' corners sharper than a right angle are cut square (CSCityTerrace.h); 0: left as painted, to compare. Every terrace tile is worked out again when it changes."),
	ECVF_Default);

// CityEditGpu B4 (wave 5 X): who works the terraces' outlines out (CSCityFieldActor.h). The GPU's by default since 11-22 (wave 6 X6, the
// main session's decision, which took differences of up to 2 ms in 8-stroke means as noise): CSCityTerraceTilesGpu.h, with the CPU's
// (CSCityTerraceTiles.h, 0) as the reference and the fallback (a run past its work cap, out of room past its most, or not read back whole is
// worked out on the CPU). Measured on L_NCCornerTest, the same 12 strokes, two clean runs of each in one session (11-22,
// Saved/CityEditGpu_Wave6/X6/Tune3; means over the 8 strokes not profiled at each spot), the GPU's with the scenes' look
// (CSCityTerraceTilesGpu.cpp's FCSCityTerraceTilesGpu_LookExtension), the GPU's without it, the CPU's:
//  - the outlines land in frame +2 or +3's network tick / in frame +3 after it / in frame +2; the network builds 18-21 ms after the stroke's
//    end (23 of 24 strokes) / 27-29 / 20-22 at a tile's middle and 32-38 at a corner;
//  - first / last ground mesh at a tile's middle 75.0 / 102.6 ms / 82.7 / 110.2 / 79.0 / 102.2; at a corner 87.6 / 104.8 / 85.6 / 111.4 /
//    96.3 / 119.1 (a corner's first mesh: the ground's slow way in 4 of 8 strokes / 3 / 4; 5-7 ms sooner with the look within each way);
//  - the longest frame from the first dab to the last mesh 25.2 ms (25.0 at the middle) / 27.0 / 35.6 (25.0 at the middle; the CPU works
//    a corner's outlines out in a 29-36 ms frame);
//  - the outlines the CPU's: 12 of 12 strokes, 0 of 1681 cells differing, both runs; the graph 7.9-8.7 ms on this RTX 5070 (41-47 before
//    wave 6 X6; FitSplit 1.8, Square 1.9-2.0, CutFind 1.3-1.5, Cut 0.8).
// Why the look (the 11-21 rounds, X6/Tune and Tune2): a stroke's end (Slate's input, or the driver's post-tick) comes after
// UEditorEngine::Tick put its frame's scene on the GPU, so the run, built on the render thread at once (0.2-1.3 ms after the stroke's end),
// starts when that scene is done (4.5-7 ms) and ends at 12.6-16 ms, past frame +2's network tick (10-12 ms); its ~8 ms put the next frame's
// scene behind, and the render thread waited 2.5-4 ms in the visibility of the frame after, until the GPU was into that scene, holding back
// every readback look queued behind it until after frame +3's network tick. The scenes' look comes after that wait. What is left: the graph
// itself, under ~4-5 ms it would come back with the cells' readback and leave the GPU no frame behind. Before wave 6: 11-20
// (Saved/CityEditGpu_Wave5/Measure) a ~45 ms GPU stall a stroke and 40-50 ms more to the mesh, off. (The wave 5 integration's hang,
// City.FieldPolygonFillGpu's fill squared ~10^9 rounds on one thread, is fixed by the shader's work cap, CSCityTerraceTilesGpu.h's
// WorkCapOf.) The tests of the GPU's outlines turn it on themselves and put it back; those of the CPU's that need it turn it off.
TAutoConsoleVariable<int32> CVarCSCityTerraceTilesGpu(
	TEXT("CSCity.TerraceTilesGpu"),
	1,
	TEXT("1 (the default): the terraces' outlines are worked out a tile at a time on the GPU (CSCityTerraceTilesGpu.h) and read back without waiting; 0: on the CPU (CSCityTerraceTiles.h), the reference and the fallback. Every terrace tile is worked out again when it changes."),
	ECVF_Default);

// CityEditGpu wave 7 T7: terraces cut by roads, the largest piece kept (the user's ruling of 2026-11-22; CSCityTerrace.h has the rule,
// CSCityTerraceCut.h how it is worked out). On by default since 2026-11-26, once the T8 tests had run on the NVIDIA card and the drag measured
// about a millisecond of game thread a round (CityEditGpu_Plan.md, wave 9); the tests and the measurements set it themselves and put it back.
TAutoConsoleVariable<int32> CVarCSCityTerraceRoadCut(
	TEXT("CSCity.TerraceRoadCut"),
	1,
	TEXT("1 (the default): where a road cuts a terrace into pieces (its surface half a step or more off the terrace's top), the largest piece stays and the rest go to the level round them (CSCityTerrace.h); 0: roads cut no terrace, the terraces as painted. Every terrace tile is worked out again when it changes."),
	ECVF_Default);

// CityEditGpu wave 8 T8, B4 (3) (the user's ruling of 2026-11-23): a level's edge cut by a road at a slant squared at the road (CSCityTerraceCut.h
// has the rule); worked out by the roads' stage with the cut, or alone where the cut is off. On by default since 2026-11-26, with the cut above;
// the tests set it themselves.
TAutoConsoleVariable<int32> CVarCSCityTerraceRoadSquare(
	TEXT("CSCity.TerraceRoadSquare"),
	1,
	TEXT("1 (the default): where a road's edge meets a terrace's edge at a slant (the acute side under 87 degrees, the road half a step or more off its top), the acute tip is cut off square to the road's edge, 3 m across, its cells to the level beside it (CSCityTerraceCut.h); 0: the edges as the cells have them. Every terrace tile is worked out again when it changes."),
	ECVF_Default);

// CityEditGpu wave 9 T8: a road's change alone works the roads' stage out over the pages round what changed (CSCityTerraceCut.h's "Bounded").
// It does nothing while both switches above are off (no stage); 0 is there to measure against and to rule it out.
TAutoConsoleVariable<int32> CVarCSCityTerraceRoadCutBound(
	TEXT("CSCity.TerraceRoadCutBound"),
	1,
	TEXT("1 (the default): a road's change alone works the roads' cut and squaring out over the pages round what changed where that comes out as every page's would, cell for cell (CSCityTerraceCut.h), else over every page; 0: always over every page. Nothing changes while CSCity.TerraceRoadCut and CSCity.TerraceRoadSquare are both 0."),
	ECVF_Default);

// CityEditGpu B4 (wave 5 X): what working the outlines out does (CSCity::FTerraceOutlineRun::Work): nothing, the tiles noted and the ring round
// them, every tile into the cache kept, every tile into a new cache.
constexpr uint8 CSCityField_WorkNone = 0;
constexpr uint8 CSCityField_WorkDirty = 1;
constexpr uint8 CSCityField_WorkAll = 2;
constexpr uint8 CSCityField_WorkFresh = 3;

// CityEditGpu wave 8 T8: what the roads' stage changed, cell by cell, between the cells it moved before and those it moves now (each kept by
// terrace tile, of whatever tiles' size): the terrace tiles (TileCells wide) and pages of the cells whose level as cut is not what it was. So a
// new cache of another tiles' size, or a stage of every tile, that moves the very same cells tells nothing (it told every tile with a cell
// moved, which had the ground written again where nothing had changed: City.GroundNetwork's "resized, again").
// CityEditGpu wave 9 T8: and the cells themselves (OutCells, if given: SquaredCells is made again at them).
void CSCityField_CutDiff(const TMap<FIntPoint, TMap<FIntPoint, int16>>& Before, const TMap<FIntPoint, TMap<FIntPoint, int16>>& After, int32 TileCells, TSet<FIntPoint>& OutTiles,
	TSet<FIntPoint>& OutPages, TSet<FIntPoint>* OutCells = nullptr)
{
	TMap<FIntPoint, int16> Was;
	for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Tile : Before) Was.Append(Tile.Value);
	TMap<FIntPoint, int16> Now;
	for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Tile : After) Now.Append(Tile.Value);
	auto Tell = [&OutTiles, &OutPages, OutCells, TileCells](const FIntPoint& Cell)
	{
		OutTiles.Add(CSCity::TerraceTileOf(Cell, TileCells));
		OutPages.Add(CSCityField_TerracePage(Cell.X, Cell.Y));
		if (OutCells) OutCells->Add(Cell);
	};
	for (const TPair<FIntPoint, int16>& Pair : Was)
	{
		const int16* Found = Now.Find(Pair.Key);
		if (!Found || *Found != Pair.Value) Tell(Pair.Key);
	}
	for (const TPair<FIntPoint, int16>& Pair : Now) if (!Was.Contains(Pair.Key)) Tell(Pair.Key);
}

// CityEditGpu wave 9 T8 (the measurement of 11-25): the same of one terrace tile's cut cells, before and after (null: none), the tiles' size the
// same: a run that merges what it read back (a road's change alone, a write's run) tells what changed by the tiles it read back alone, each
// cell in one tile's map, instead of every cut cell of the map copied and flattened twice (0.9 ms a round of a road dragged on L_NCCornerTest).
void CSCityField_CutDiffTile(const TMap<FIntPoint, int16>* Before, const TMap<FIntPoint, int16>* After, int32 TileCells, TSet<FIntPoint>& OutTiles, TSet<FIntPoint>& OutPages,
	TSet<FIntPoint>& OutCells)
{
	auto Tell = [&OutTiles, &OutPages, &OutCells, TileCells](const FIntPoint& Cell)
	{
		OutTiles.Add(CSCity::TerraceTileOf(Cell, TileCells));
		OutPages.Add(CSCityField_TerracePage(Cell.X, Cell.Y));
		OutCells.Add(Cell);
	};
	if (Before)
	{
		for (const TPair<FIntPoint, int16>& Pair : *Before)
		{
			const int16* Found = After ? After->Find(Pair.Key) : nullptr;
			if (!Found || *Found != Pair.Value) Tell(Pair.Key);
		}
	}
	if (After) for (const TPair<FIntPoint, int16>& Pair : *After) if (!Before || !Before->Contains(Pair.Key)) Tell(Pair.Key);
}

// CityEditGpu wave 9 T8 (the measurements of 11-25 and 11-26): a cell's level as the ground reads it where it is not as painted, put in
// SquaredCells (or taken out, and its page's entry with its last cell): the last tile's, row by row, of those that move it (FTerraceTileCache::
// AllMoved's order; a tile reads and moves its own cells and the ring round it: those within two rings of the cell's own tile looked at), else
// the roads' cut's (CutCells, kept by the cell's own tile). TerraceChains makes again only the cells whose cut changed and those the tiles that
// came out different moved, before or after: the same as SquaredCells made all at once (CSCityField_SquaredAll), at a few cells a round.
void CSCityField_SquaredCell(const FIntPoint& Cell, const TMap<FIntPoint, TMap<FIntPoint, int16>>& CutCells, const CSCity::FTerraceTileCache& Tiles, TMap<FIntPoint, TMap<FIntPoint, int16>>& Squared)
{
	const FIntPoint Own = CSCity::TerraceTileOf(Cell, Tiles.GetTileCells());
	const int16* Level = nullptr;
	for (int32 Y = Own.Y - 2; Y <= Own.Y + 2; Y++)
	{
		for (int32 X = Own.X - 2; X <= Own.X + 2; X++)
		{
			const CSCity::FTerraceTile* Tile = Tiles.Find(FIntPoint(X, Y));
			const int16* Found = Tile ? Tile->Moved.Find(Cell) : nullptr;
			if (Found) Level = Found;
		}
	}
	if (!Level)
	{
		const TMap<FIntPoint, int16>* Cut = CutCells.Find(Own);
		if (Cut) Level = Cut->Find(Cell);
	}
	const FIntPoint Page = CSCityField_TerracePage(Cell.X, Cell.Y);
	if (Level)
	{
		Squared.FindOrAdd(Page).Add(Cell, *Level);
		return;
	}
	TMap<FIntPoint, int16>* Entry = Squared.Find(Page);
	if (!Entry) return;
	Entry->Remove(Cell);
	if (Entry->Num() == 0) Squared.Remove(Page);
}

// Every page's cells as the ground reads them where they are not as painted, all at once (SquaredCells as a whole, the field's way before the
// pages were kept one at a time; a new cache's, and a check of theirs).
TMap<FIntPoint, TMap<FIntPoint, int16>> CSCityField_SquaredAll(const TMap<FIntPoint, TMap<FIntPoint, int16>>& CutCells, const CSCity::FTerraceTileCache& Tiles)
{
	TMap<FIntPoint, TMap<FIntPoint, int16>> Out;
	for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Tile : CutCells) for (const TPair<FIntPoint, int16>& Pair : Tile.Value) Out.FindOrAdd(CSCityField_TerracePage(Pair.Key.X, Pair.Key.Y)).Add(Pair.Key, Pair.Value);
	for (const TPair<FIntPoint, int16>& Pair : Tiles.AllMoved()) Out.FindOrAdd(CSCityField_TerracePage(Pair.Key.X, Pair.Key.Y)).Add(Pair.Key, Pair.Value);
	return Out;
}

// CityEditGpu B4 (wave 4 W): a cell of each terrace tile (TileCells wide, CSCityTerraceTiles.h) with any cell painted, which is what
// FTerraceTileCache::RecomputeAll takes of the painted cells.
TArray<FIntPoint> CSCityField_PaintedTiles(const TMap<FIntPoint, FCSCityTerracePage>& TerracePages, int32 TileCells)
{
	TSet<FIntPoint> Tiles;
	for (const TPair<FIntPoint, FCSCityTerracePage>& Pair : TerracePages)
	{
		const FCSCityTerracePage& Page = Pair.Value;
		if (Page.Cells.Num() == 0 && Page.Uniform == CSCity::TerraceNone) continue;
		const FIntPoint First = Pair.Key * CSCity::TerracePageCells;
		const FIntPoint Last = First + FIntPoint(CSCity::TerracePageCells - 1, CSCity::TerracePageCells - 1);
		const FIntPoint Low = CSCity::TerraceTileOf(First, TileCells);
		const FIntPoint High = CSCity::TerraceTileOf(Last, TileCells);
		for (int32 TileY = Low.Y; TileY <= High.Y; TileY++)
		{
			for (int32 TileX = Low.X; TileX <= High.X; TileX++)
			{
				const FIntPoint Tile(TileX, TileY);
				// A page all one level paints every cell of it; else the tile's part of the page, until a painted cell.
				bool bAny = Page.Cells.Num() == 0;
				const FIntPoint From = First.ComponentMax(Tile * TileCells);
				const FIntPoint To = Last.ComponentMin(Tile * TileCells + FIntPoint(TileCells - 1, TileCells - 1));
				for (int32 Y = From.Y; Y <= To.Y && !bAny; Y++)
				{
					for (int32 X = From.X; X <= To.X && !bAny; X++) bAny = Page.Cells[(Y - First.Y) * CSCity::TerracePageCells + (X - First.X)] != CSCity::TerraceNone;
				}
				if (bAny) Tiles.Add(Tile);
			}
		}
	}
	TArray<FIntPoint> Cells;
	Cells.Reserve(Tiles.Num());
	for (const FIntPoint& Tile : Tiles) Cells.Add(Tile * TileCells);
	return Cells;
}

// CityEditGpu B4 (wave 4 W): the terrace cells as painted, read from any number of threads at once while nothing changes the pages (the terrace
// tiles worked out in parallel, CSCityTerraceTiles.h): a table of the pages over the box round them, made once (none past it). Pages so far apart
// that the table would be over 4M entries are read from their own map instead.
class FCSCityField_TerraceReader
{
public:
	explicit FCSCityField_TerraceReader(const TMap<FIntPoint, FCSCityTerracePage>& InPages)
		: Pages(InPages)
	{
		if (Pages.Num() == 0) return;
		FIntPoint Min(MAX_int32, MAX_int32);
		FIntPoint Max(MIN_int32, MIN_int32);
		for (const TPair<FIntPoint, FCSCityTerracePage>& Pair : Pages)
		{
			Min = Min.ComponentMin(Pair.Key);
			Max = Max.ComponentMax(Pair.Key);
		}
		const int64 Count = int64(Max.X - Min.X + 1) * int64(Max.Y - Min.Y + 1);
		if (Count > 4 * 1024 * 1024) return;
		First = Min;
		Size = Max - Min + FIntPoint(1, 1);
		Table.Init(nullptr, int32(Count));
		for (const TPair<FIntPoint, FCSCityTerracePage>& Pair : Pages) Table[(Pair.Key.Y - Min.Y) * Size.X + (Pair.Key.X - Min.X)] = &Pair.Value;
		bTable = true;
	}

	int16 operator()(int32 X, int32 Y) const
	{
		const FIntPoint Key = CSCityField_TerracePage(X, Y);
		const FCSCityTerracePage* Page = nullptr;
		if (bTable)
		{
			const FIntPoint At = Key - First;
			if (At.X < 0 || At.Y < 0 || At.X >= Size.X || At.Y >= Size.Y) return CSCity::TerraceNone;
			Page = Table[At.Y * Size.X + At.X];
		}
		else Page = Pages.Find(Key);
		if (!Page) return CSCity::TerraceNone;
		return Page->Cells.Num() > 0 ? Page->Cells[CSCityField_TerraceIndex(X, Y)] : Page->Uniform;
	}

private:
	const TMap<FIntPoint, FCSCityTerracePage>& Pages;
	TArray<const FCSCityTerracePage*> Table;
	FIntPoint First = FIntPoint::ZeroValue;
	FIntPoint Size = FIntPoint::ZeroValue;
	bool bTable = false;
};

// CityEditGpu B4 (wave 4 W): an open stretch's end on its tile's border (where the stretch of the tile beyond that goes on from it takes the way
// before or after its edge there from it: the ground's GatherGroundTerraces), the levels it parts, whether the stretch starts there, its edge's
// way there.
struct FCSCityField_TileEnd
{
	FVector2D At = FVector2D::ZeroVector;
	FVector2D Way = FVector2D::ZeroVector;
	int16 Left = CSCity::TerraceNone;
	int16 Right = CSCity::TerraceNone;
	bool bStart = false;

	bool operator==(const FCSCityField_TileEnd& Other) const { return At == Other.At && Way == Other.Way && Left == Other.Left && Right == Other.Right && bStart == Other.bStart; }
};

// A tile's stretches' ends on its border (world cm), and the pages of the cells it moved.
struct FCSCityField_TileBefore
{
	TArray<FCSCityField_TileEnd> Ends;
	TSet<FIntPoint> MovedPages;
	// CityEditGpu wave 9 T8: the cells it moved (SquaredCells made again at them where it came out different).
	TArray<FIntPoint> MovedCells;
};

void CSCityField_TileEnds(const CSCity::FTerraceTile* Tile, const FBox2D& Box, TArray<FCSCityField_TileEnd>& Out)
{
	Out.Reset();
	if (!Tile) return;
	auto OnBorder = [&Box](const FVector2D& P) { return P.X == Box.Min.X || P.X == Box.Max.X || P.Y == Box.Min.Y || P.Y == Box.Max.Y; };
	for (const CSCity::FTerraceChain& Chain : Tile->Chains)
	{
		const int32 N = Chain.Points.Num();
		if (Chain.bClosed || N < 2) continue;
		if (OnBorder(Chain.Points[0])) Out.Add({ Chain.Points[0], (Chain.Points[1] - Chain.Points[0]).GetSafeNormal(), Chain.Left, Chain.Right, true });
		if (OnBorder(Chain.Points[N - 1])) Out.Add({ Chain.Points[N - 1], (Chain.Points[N - 1] - Chain.Points[N - 2]).GetSafeNormal(), Chain.Left, Chain.Right, false });
	}
}

// CityEditGpu G4: what the map's preview draws its terraces' edges in (over everything, as the map's lines; Scripts/CS2Road/
// MakeCityFieldMapMaterial.py makes it), and the width of an edge (cm).
const TCHAR* const CSCityField_MapMaterial = TEXT("/PCGPlugins/CSRoadNet/Editor/M_CityFieldMap.M_CityFieldMap");
constexpr float CSCityField_MapEdgeWidth = 15.0f;
// The preview's box from the map's height, up and down (cm): the terraces' edges lie at their levels' tops.
constexpr double CSCityField_MapReach = 200000.0;

// What each channel's values look like on the map.
FColor CSCityField_Color(ECSCityFieldChannel Channel, uint8 Cell, int8 Height, uint8 Style)
{
	const uint8 Alpha = 110;
	switch (Channel)
	{
	case ECSCityFieldChannel::BuildingStyle:
	{
		// A hue a style, round the wheel by the golden angle so that neighbouring numbers differ.
		if (Style == 0) break;
		FLinearColor Hue = FLinearColor::MakeFromHSV8(uint8((uint32(Style) * 97u) & 255u), 200, 240);
		FColor Out = Hue.ToFColor(true);
		Out.A = Alpha;
		return Out;
	}
	case ECSCityFieldChannel::Overhang:
		if ((Cell & CSCityField_OverhangMask) == uint8(ECSCityOverhangField::Always)) return FColor(255, 150, 30, Alpha);
		if ((Cell & CSCityField_OverhangMask) == uint8(ECSCityOverhangField::Never)) return FColor(40, 120, 255, Alpha);
		break;
	case ECSCityFieldChannel::CornerStyle:
		switch (ECSCityCornerStyle((Cell & CSCityField_CornerMask) >> 2))
		{
		case ECSCityCornerStyle::Square: return FColor(200, 200, 200, Alpha);
		case ECSCityCornerStyle::Chamfer: return FColor(40, 220, 230, Alpha);
		case ECSCityCornerStyle::Round: return FColor(240, 60, 220, Alpha);
		case ECSCityCornerStyle::RoundLarge: return FColor(130, 60, 240, Alpha);
		default: break;
		}
		break;
	case ECSCityFieldChannel::Elevation:
		if (Height > 0) return FColor(uint8(FMath::Min(120 + int32(Height) * 6, 255)), 90, 40, Alpha);
		if (Height < 0) return FColor(40, 90, uint8(FMath::Min(120 - int32(Height) * 6, 255)), Alpha);
		break;
	// The prop layers' colours are their own (CSCityFieldProps.cpp), and so are the building maps' (CSCityFieldBuildingMaps.cpp) and the
	// building bitmap's (CSCityFieldBuildingBitmap.cpp).
	case ECSCityFieldChannel::PropType: case ECSCityFieldChannel::PropDensity: case ECSCityFieldChannel::PropDirt:
	case ECSCityFieldChannel::BuildingDensity: case ECSCityFieldChannel::BuildingSize: case ECSCityFieldChannel::BuildingStoreys: case ECSCityFieldChannel::BuildingFacing:
	case ECSCityFieldChannel::BuildingBitmap:
	case ECSCityFieldChannel::Terrace:
		break;
	}
	return FColor(0, 0, 0, 0);
}

// CityEditGpu A2: a piece of the map's tiles made: the box round them, and their order by colour.
void CSCityField_FinishTiles(ACSCityFieldActor::FMapTileSet& Set)
{
	Set.ByColor.Reset(Set.Tiles.Num());
	for (int32 I = 0; I < Set.Tiles.Num(); I++)
	{
		Set.Box += Set.Tiles[I].Box.Min;
		Set.Box += Set.Tiles[I].Box.Max;
		Set.ByColor.Add(I);
	}
	const TArray<ACSCityFieldActor::FMapTile>& Tiles = Set.Tiles;
	Set.ByColor.Sort([&Tiles](int32 A, int32 B) { return Tiles[A].Color.DWColor() < Tiles[B].Color.DWColor(); });
}

// CityEditGpu A2: what of the lines lies off every one of the pages (64 m squares of the terraces), cut where they cross into one. CityEditGpu
// B4 (wave 4 W): the lines of every set (a terrace tile's each), as one set.
TSharedRef<ACSCityFieldActor::FMapLineSet> CSCityField_LinesOff(const TArray<TSharedPtr<const ACSCityFieldActor::FMapLineSet>>& Sets, const TSet<FIntPoint>& Pages)
{
	TSharedRef<ACSCityFieldActor::FMapLineSet> Out = MakeShared<ACSCityFieldActor::FMapLineSet>();
	TArray<ACSCityFieldActor::FMapLine> All;
	for (const TSharedPtr<const ACSCityFieldActor::FMapLineSet>& Set : Sets) if (Set) All.Append(Set->Lines);
	TArray<FVector2D, TInlineAllocator<8>> Spans;
	for (const ACSCityFieldActor::FMapLine& Line : All)
	{
		const FVector2D A(Line.A);
		const FVector2D D = FVector2D(Line.B) - A;
		FBox2D Box(ForceInit);
		Box += A;
		Box += FVector2D(Line.B);
		const FIntPoint Low(FMath::FloorToInt32(Box.Min.X / CSCityField_TerracePageCm), FMath::FloorToInt32(Box.Min.Y / CSCityField_TerracePageCm));
		const FIntPoint High(FMath::FloorToInt32(Box.Max.X / CSCityField_TerracePageCm), FMath::FloorToInt32(Box.Max.Y / CSCityField_TerracePageCm));
		// Where along it it is on each page of the stroke's.
		Spans.Reset();
		for (int32 PageY = Low.Y; PageY <= High.Y; PageY++)
		{
			for (int32 PageX = Low.X; PageX <= High.X; PageX++)
			{
				if (!Pages.Contains(FIntPoint(PageX, PageY))) continue;
				const FVector2D Min(PageX * CSCityField_TerracePageCm, PageY * CSCityField_TerracePageCm);
				const FVector2D Max = Min + FVector2D(CSCityField_TerracePageCm);
				double T0 = 0.0;
				double T1 = 1.0;
				bool bOn = true;
				for (int32 Axis = 0; Axis < 2 && bOn; Axis++)
				{
					if (FMath::Abs(D[Axis]) < 1e-9)
					{
						bOn = A[Axis] >= Min[Axis] && A[Axis] <= Max[Axis];
						continue;
					}
					const double Ta = (Min[Axis] - A[Axis]) / D[Axis];
					const double Tb = (Max[Axis] - A[Axis]) / D[Axis];
					T0 = FMath::Max(T0, FMath::Min(Ta, Tb));
					T1 = FMath::Min(T1, FMath::Max(Ta, Tb));
					bOn = T0 <= T1;
				}
				if (bOn) Spans.Add(FVector2D(T0, T1));
			}
		}
		auto Emit = [&](double From, double To)
		{
			if (To - From <= 1e-6) return;
			ACSCityFieldActor::FMapLine& Piece = Out->Lines.Add_GetRef(Line);
			Piece.A = FMath::Lerp(Line.A, Line.B, From);
			Piece.B = FMath::Lerp(Line.A, Line.B, To);
			Out->Box += Piece.A;
			Out->Box += Piece.B;
		};
		if (Spans.Num() == 0)
		{
			Out->Lines.Add(Line);
			Out->Box += Line.A;
			Out->Box += Line.B;
			continue;
		}
		Spans.Sort([](const FVector2D& P, const FVector2D& Q) { return P.X < Q.X; });
		double T = 0.0;
		for (const FVector2D& Span : Spans)
		{
			if (Span.X > T) Emit(T, Span.X);
			T = FMath::Max(T, Span.Y);
		}
		if (T < 1.0) Emit(T, 1.0);
	}
	return Out;
}

// The map: its flat tiles drawn over everything, a mesh a colour, and its lines. Its pieces are the field's, which never changes one once
// made (CityEditGpu A2): a dab makes the proxy again from pieces most of which it had already. CityEditGpu G4: and a stroke's preview, from
// the meshes on the GPU (CSCityFieldGpu.h's CollectMapPreview), drawn as the tiles are.
class FCSCityFieldMapProxy final : public FPrimitiveSceneProxy
{
public:
	FCSCityFieldMapProxy(const UCSCityFieldMapComponent* Component, TArray<TSharedPtr<const ACSCityFieldActor::FMapTileSet>> InTiles, TArray<TSharedPtr<const ACSCityFieldActor::FMapLineSet>> InLines, double InZ,
		TSharedPtr<CSCity::FMapPreviewGpu> InPreview, UMaterialInterface* EdgeMaterial)
		: FPrimitiveSceneProxy(Component), Tiles(MoveTemp(InTiles)), Lines(MoveTemp(InLines)), Z(InZ), bAlways(Component->bAlwaysShow), Preview(MoveTemp(InPreview)),
		EdgeProxy(EdgeMaterial ? EdgeMaterial->GetRenderProxy() : nullptr)
	{
		bWillEverBeLit = false;
	}

	virtual SIZE_T GetTypeHash() const override
	{
		static size_t UniquePointer;
		return reinterpret_cast<size_t>(&UniquePointer);
	}

	virtual uint32 GetMemoryFootprint() const override { return sizeof(*this) + GetAllocatedSize(); }
	uint32 GetAllocatedSize() const
	{
		SIZE_T Size = Tiles.GetAllocatedSize() + Lines.GetAllocatedSize();
		for (const TSharedPtr<const ACSCityFieldActor::FMapTileSet>& Set : Tiles) Size += Set ? Set->Tiles.GetAllocatedSize() : 0;
		for (const TSharedPtr<const ACSCityFieldActor::FMapLineSet>& Set : Lines) Size += Set ? Set->Lines.GetAllocatedSize() : 0;
		return FPrimitiveSceneProxy::GetAllocatedSize() + uint32(Size);
	}

	virtual FPrimitiveViewRelevance GetViewRelevance(const FSceneView* View) const override
	{
		FPrimitiveViewRelevance Result;
		const bool bShown = IsShown(View) && (bAlways || IsSelected() || IsIndividuallySelected());
		Result.bDrawRelevance = bShown;
		Result.bDynamicRelevance = true;
		Result.bShadowRelevance = false;
		Result.bEditorPrimitiveRelevance = UseEditorCompositing(View);
		Result.bSeparateTranslucency = bShown;
		Result.bNormalTranslucency = bShown;
		return Result;
	}

	virtual void GetDynamicMeshElements(const TArray<const FSceneView*>& Views, const FSceneViewFamily& ViewFamily, uint32 VisibilityMap, FMeshElementCollector& Collector) const override
	{
		if (!GEngine || !GEngine->DebugMeshMaterial) return;
		for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
		{
			if (!(VisibilityMap & (1 << ViewIndex))) continue;
			// The terraces' straight edges (during a terrace stroke, its preview), over the tiles.
			FPrimitiveDrawInterface* PDI = Collector.GetPDI(ViewIndex);
			for (const TSharedPtr<const ACSCityFieldActor::FMapLineSet>& Set : Lines) if (Set) for (const ACSCityFieldActor::FMapLine& Line : Set->Lines) PDI->DrawLine(Line.A, Line.B, Line.Color, SDPG_Foreground, 6.0f);
			// The tiles of a colour as one mesh, the colours in order.
			TMap<uint32, int32> ByColor;
			TArray<FColor> Colors;
			TArray<TUniquePtr<FDynamicMeshBuilder>> Builders;
			const FVector3f Tangent(1.0f, 0.0f, 0.0f);
			const FVector3f Bitangent(0.0f, 1.0f, 0.0f);
			const FVector3f Normal(0.0f, 0.0f, 1.0f);
			for (const TSharedPtr<const ACSCityFieldActor::FMapTileSet>& Set : Tiles)
			{
				if (!Set) continue;
				// A piece's tiles a colour at a time (FMapTileSet::ByColor), into that colour's mesh.
				for (int32 K = 0; K < Set->ByColor.Num();)
				{
					const FColor Color = Set->Tiles[Set->ByColor[K]].Color;
					int32* Found = ByColor.Find(Color.DWColor());
					if (!Found)
					{
						Found = &ByColor.Add(Color.DWColor(), Builders.Num());
						Builders.Add(MakeUnique<FDynamicMeshBuilder>(Views[ViewIndex]->GetFeatureLevel()));
						Colors.Add(Color);
					}
					FDynamicMeshBuilder& Builder = *Builders[*Found];
					for (; K < Set->ByColor.Num() && Set->Tiles[Set->ByColor[K]].Color == Color; K++)
					{
						const FBox2D& Box = Set->Tiles[Set->ByColor[K]].Box;
						const int32 V = Builder.AddVertex(FVector3f(FVector(Box.Min.X, Box.Min.Y, Z)), FVector2f(0.0f, 0.0f), Tangent, Bitangent, Normal, Color);
						Builder.AddVertex(FVector3f(FVector(Box.Max.X, Box.Min.Y, Z)), FVector2f(1.0f, 0.0f), Tangent, Bitangent, Normal, Color);
						Builder.AddVertex(FVector3f(FVector(Box.Max.X, Box.Max.Y, Z)), FVector2f(1.0f, 1.0f), Tangent, Bitangent, Normal, Color);
						Builder.AddVertex(FVector3f(FVector(Box.Min.X, Box.Max.Y, Z)), FVector2f(0.0f, 1.0f), Tangent, Bitangent, Normal, Color);
						Builder.AddTriangle(V, V + 2, V + 1);
						Builder.AddTriangle(V, V + 3, V + 2);
					}
				}
			}
			TArray<int32> Order;
			for (int32 I = 0; I < Builders.Num(); I++) Order.Add(I);
			Order.Sort([&Colors](int32 A, int32 B) { return Colors[A].DWColor() < Colors[B].DWColor(); });
			for (const int32 I : Order)
			{
				FColoredMaterialRenderProxy* Colored = &Collector.AllocateOneFrameResource<FColoredMaterialRenderProxy>(GEngine->DebugMeshMaterial->GetRenderProxy(), Colors[I]);
				Builders[I]->GetMesh(FMatrix::Identity, Colored, SDPG_Foreground, /*bDisableBackfaceCulling*/ true, /*bReceivesDecals*/ false, ViewIndex, Collector);
			}
			// CityEditGpu G4: a stroke's preview: its fills in the tiles' material and colours, its edges over everything, as the lines.
			const FMaterialRenderProxy* Tile = GEngine->DebugMeshMaterial->GetRenderProxy();
			if (Preview) CSCity::CollectMapPreview(*Preview, ViewIndex, Collector, Tile, EdgeProxy ? EdgeProxy : Tile);
		}
	}

private:
	TArray<TSharedPtr<const ACSCityFieldActor::FMapTileSet>> Tiles;
	TArray<TSharedPtr<const ACSCityFieldActor::FMapLineSet>> Lines;
	double Z;
	bool bAlways;
	TSharedPtr<CSCity::FMapPreviewGpu> Preview;
	const FMaterialRenderProxy* EdgeProxy;
};
}

UCSCityFieldMapComponent::UCSCityFieldMapComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsEditorOnly = true;
	bHiddenInGame = true;
	CastShadow = false;
	SetCollisionEnabled(ECollisionEnabled::NoCollision);
}

FPrimitiveSceneProxy* UCSCityFieldMapComponent::CreateSceneProxy()
{
	const ACSCityFieldActor* Field = Cast<ACSCityFieldActor>(GetOwner());
	if (!Field) return nullptr;
	TArray<TSharedPtr<const ACSCityFieldActor::FMapTileSet>> Tiles;
	TArray<TSharedPtr<const ACSCityFieldActor::FMapLineSet>> Lines;
	Field->MapSets(Tiles, Lines);
	int32 Count = 0;
	for (const TSharedPtr<const ACSCityFieldActor::FMapTileSet>& Set : Tiles) Count += Set ? Set->Tiles.Num() : 0;
	for (const TSharedPtr<const ACSCityFieldActor::FMapLineSet>& Set : Lines) Count += Set ? Set->Lines.Num() : 0;
	// CityEditGpu G4: a stroke's preview drawn too (a first stroke on a field with nothing painted yet has nothing else).
	if (Count == 0 && !Field->HasMapPreview()) return nullptr;
	return new FCSCityFieldMapProxy(this, MoveTemp(Tiles), MoveTemp(Lines), GetComponentLocation().Z, Field->MapPreviewMeshes(), Field->MapPreviewEdgeMaterial());
}

FBoxSphereBounds UCSCityFieldMapComponent::CalcBounds(const FTransform& LocalToWorld) const
{
	const ACSCityFieldActor* Field = Cast<ACSCityFieldActor>(GetOwner());
	const double Z = LocalToWorld.GetLocation().Z;
	FBox Painted(ForceInit);
	if (Field)
	{
		// The pieces' boxes, which are their tiles' and lines' (CityEditGpu A2: not each tile and line again).
		TArray<TSharedPtr<const ACSCityFieldActor::FMapTileSet>> Tiles;
		TArray<TSharedPtr<const ACSCityFieldActor::FMapLineSet>> Lines;
		Field->MapSets(Tiles, Lines);
		for (const TSharedPtr<const ACSCityFieldActor::FMapTileSet>& Set : Tiles)
		{
			if (!Set || !Set->Box.bIsValid) continue;
			Painted += FVector(Set->Box.Min, Z - 100.0);
			Painted += FVector(Set->Box.Max, Z + 100.0);
		}
		for (const TSharedPtr<const ACSCityFieldActor::FMapLineSet>& Set : Lines) if (Set && Set->Box.IsValid) Painted += Set->Box;
		// CityEditGpu G4: a stroke's preview's pages.
		const FBox Preview = Field->MapPreviewBounds();
		if (Preview.IsValid) Painted += Preview;
	}
	if (!Painted.IsValid) return FBoxSphereBounds(LocalToWorld.GetLocation(), FVector(100.0), 100.0);
	return FBoxSphereBounds(Painted.ExpandBy(100.0));
}

ACSCityFieldActor::ACSCityFieldActor()
{
	PrimaryActorTick.bCanEverTick = false;
	Brush = CreateDefaultSubobject<UBoxComponent>(TEXT("Brush"));
	Brush->SetBoxExtent(FVector(2000.0, 2000.0, 1000.0));
	Brush->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Brush->SetHiddenInGame(true);
	RootComponent = Brush;
	Map = CreateDefaultSubobject<UCSCityFieldMapComponent>(TEXT("Map"));
	Map->SetupAttachment(Brush);
	Map->SetUsingAbsoluteRotation(true);
	Map->SetUsingAbsoluteScale(true);
}

ACSCityFieldActor* ACSCityFieldActor::Find(const UWorld* World)
{
	if (!World) return nullptr;
	for (TActorIterator<ACSCityFieldActor> It(World); It; ++It)
	{
		if (!IsValid(*It)) continue;
		// CityEditGpu G1: caught up with the GPU before anything reads it, on other threads too (FillGroundHeightMap).
		It->EnsureCpuCopy();
		return *It;
	}
	return nullptr;
}

bool ACSCityFieldActor::IsReadbackPending(const UWorld* World)
{
	if (!World) return false;
	bool bPending = false;
	for (TActorIterator<ACSCityFieldActor> It(World); It; ++It)
	{
		if (!IsValid(*It)) continue;
		// What has come back lands now, never waiting: whoever asks (a road network's tick) need not wait for the field's own ticker.
		// CityEditGpu B4 (wave 5 X): and the GPU's outlines are started if they are wanted, so that the asker waits for them, not in TerraceChains;
		// once back they land here too (not only by the writes' ticker, which an asker's tick need not run).
		if (IsInGameThread())
		{
			It->LandReadbacks(/*bWait*/ false);
			It->KickOutlines();
			It->LandOutlines();
			if (It->ManualGpu) It->ManualGpu->LandReadbacks(/*bWait*/ false);
		}
		bPending |= It->IsReadbackPending();
	}
	return bPending;
}

bool ACSCityFieldActor::IsReadbackPending() const
{
	// CityLotEdit: and the manual buildings an edit moved, on their way back.
	return bStrokeOn || bStrokeEnding || Readbacks.Num() > 0 || OutlineRunPending() || (ManualGpu && ManualGpu->IsReadbackPending());
}

bool ACSCityFieldActor::TerraceOutlinesOnGpu()
{
	// CityEditGpu B4 (wave 5 X): with no renderer (a commandlet, -nullrhi) there is no GPU to work them out on.
	return CVarCSCityTerraceTilesGpu.GetValueOnAnyThread() != 0 && FApp::CanEverRender();
}

bool ACSCityFieldActor::TerraceRoadCutOn()
{
	return CVarCSCityTerraceRoadCut.GetValueOnAnyThread() != 0;
}

uint32 ACSCityFieldActor::TerraceRoadWork()
{
	return (TerraceRoadCutOn() ? CSCity::TerraceCut::WorkCut : 0u) | (CVarCSCityTerraceRoadSquare.GetValueOnAnyThread() != 0 ? CSCity::TerraceCut::WorkSquare : 0u);
}

// What the cache of terrace tiles was worked out with of the roads' stage (TerraceRoadWork): switched, the cache is made anew.
static uint32 CSCityField_RoadKey()
{
	return ACSCityFieldActor::TerraceRoadWork();
}

void ACSCityFieldActor::RoadsChanged(UWorld* World, const FBox2D& Box)
{
	if (!World || !Box.bIsValid) return;
	for (TActorIterator<ACSCityFieldActor> It(World); It; ++It) if (IsValid(*It)) It->RoadsChanged(Box);
}

void ACSCityFieldActor::RoadsChanged(const FBox2D& Box)
{
	if (!Box.bIsValid || TerraceRoadWork() == 0u || IsTemplate()) return;
	// CityEditGpu wave 7 T7: only where the box reaches a page painted (on the CPU, or by a stroke on the GPU): a cut cell lies on one.
	TArray<FIntPoint> Keys;
	TerracePages.GetKeys(Keys);
	if (TerraceGpu) Keys.Append(TerraceGpu->Pool.ViewedPages());
	bool bReaches = false;
	for (const FIntPoint& Key : Keys)
	{
		const FVector2D Min = FVector2D(Key) * CSCityField_TerracePageCm;
		bReaches = FBox2D(Min, Min + FVector2D(CSCityField_TerracePageCm)).Intersect(Box);
		if (bReaches) break;
	}
	if (!bReaches) return;
	// The outlines are worked out again (bCutStale, which TerraceChains takes as work of its own). CityEditGpu wave 8 T8: not another revision of
	// the cells, which had TerraceChains take the network's tiles' size again at once, so that a ground tile size changed had every terrace tile
	// made anew by the build after the one the size changed in, and the ground written twice (City.GroundNetwork's "resized, again"); and not a
	// write of the cells either (RoadWrites, not TerraceWrites), so that a run on its way still fits and lands: the next run, started once it has
	// been taken, takes the roads as they are then (at the top of CSCityFieldActor.h).
	RoadWrites++;
	bCutStale = true;
	StartFieldTicker();
}

TMap<FIntPoint, int16> ACSCityFieldActor::TerraceCutCellsForTest() const
{
	TerraceChains();
	TMap<FIntPoint, int16> Out;
	for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Pair : CutCells) Out.Append(Pair.Value);
	return Out;
}

TSet<FIntPoint> ACSCityFieldActor::TerraceCutMovedForTest() const
{
	TerraceChains();
	TSet<FIntPoint> Out;
	for (const TPair<FIntPoint, TArray<FIntPoint>>& Pair : CutMovedCells) Out.Append(Pair.Value);
	return Out;
}

bool ACSCityFieldActor::SquaredCellsWholeForTest() const
{
	TerraceChains();
	if (!TerraceTiles) return SquaredCells.Num() == 0;
	const TMap<FIntPoint, TMap<FIntPoint, int16>> Whole = CSCityField_SquaredAll(CutCells, *TerraceTiles);
	if (Whole.Num() != SquaredCells.Num()) return false;
	for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Pair : Whole)
	{
		const TMap<FIntPoint, int16>* Kept = SquaredCells.Find(Pair.Key);
		if (!Kept || !Kept->OrderIndependentCompareEqual(Pair.Value)) return false;
	}
	return true;
}

bool ACSCityFieldActor::RoadRunOnItsWayForTest() const
{
	return OutlineRun && OutlineRun->bRoadOnly && !OutlineRun->bLanded;
}

void ACSCityFieldActor::SettleTerracesForTest() const
{
	// CityEditGpu C3: what the networks' maps changed told (a build that waits ticks nothing), and their mirrors caught up (a road's change
	// alone waits for them).
	if (UWorld* InWorld = GetWorld()) for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(InWorld)) if (IsValid(Network)) Network->TellTerraceCut();
	TArray<CSCity::FTerraceCutNetIn> Nets;
	CutMaps(Nets);
	for (const CSCity::FTerraceCutNetIn& Net : Nets) if (Net.Map) Net.Map->CatchUpMirror();
	EnsureCpuCopy();
	for (int32 Round = 0; Round < 4 && (bCutStale || OutlineRunPending()); Round++)
	{
		KickOutlines();
		if (OutlineRun && OutlineRun->Run && !OutlineRun->bLanded) OutlineRun->Run->Wait();
		TerraceChains();
	}
}

void ACSCityFieldActor::CutMaps(TArray<CSCity::FTerraceCutNetIn>& Out) const
{
	// CityEditGpu C3: a test's in place of the networks'.
	if (CutMapsForTest)
	{
		CutMapsForTest(Out);
		Out.RemoveAll([](const CSCity::FTerraceCutNetIn& Net) { return Net.Map == nullptr; });
		return;
	}
	// Every network that cuts (ACSRoadNetworkActor::TerraceCutMap), by its path.
	UWorld* InWorld = GetWorld();
	if (!InWorld) return;
	TArray<ACSRoadNetworkActor*> Networks;
	for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(InWorld)) if (IsValid(Network) && !Network->IsActorBeingDestroyed()) Networks.Add(Network);
	Networks.Sort([](const ACSRoadNetworkActor& A, const ACSRoadNetworkActor& B) { return A.GetPathName() < B.GetPathName(); });
	for (const ACSRoadNetworkActor* Network : Networks) if (const CSRoad::FRoadMapGpu* RoadMap = Network->TerraceCutMap()) Out.Add({ Network->GetPathName(), RoadMap });
}

bool ACSCityFieldActor::TakeCutRoads(const TArray<CSCity::FTerraceCutNetIn>& Nets, TSharedPtr<const CSCity::FTerraceCutRoads>& OutRoads) const
{
	OutRoads.Reset();
	for (const CSCity::FTerraceCutNetIn& Net : Nets) if (!Net.Map->IsMirrorAt(Net.Map->GetSerial())) return false;
	const TSharedRef<const CSCity::FTerraceCutRoads> Roads = CSCity::MakeTerraceCutRoads(Nets, LastRoads.Get());
	LastRoads = Roads;
	OutRoads = Roads;
	// The roads the maps' grid bins nowhere (a box past 2 km): told once (the user's ruling of 11-30), again only where their count changes.
	for (const CSCity::FTerraceCutRoadsNet& Net : Roads->Nets)
	{
		int32& Warned = WarnedUnbinned.FindOrAdd(Net.Who);
		if (Net.NumUnbinned > 0 && Net.NumUnbinned != Warned) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %d roads of %s span more than the road map's grid takes (a box past 2 km): they cut no terrace, as the ground does not take them"), *GetName(), Net.NumUnbinned, *Net.Who);
		Warned = Net.NumUnbinned;
	}
	return true;
}

void ACSCityFieldActor::CutOnCpu(int32 TileCells, TSet<FIntPoint>& OutChanged, TSet<FIntPoint>& OutPages, TSet<FIntPoint>& OutCells) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_CutOnCpu);
	// CityEditGpu wave 7 T7: the CPU's twin over every painted page (CSCityTerraceCut.h), by terrace tile; the tiles whose cells came out
	// different told (compared here, cell by cell: this is the CPU's path, the reference, as its tiles are compared with those kept).
	TMap<FIntPoint, TMap<FIntPoint, int16>> Now;
	// CityEditGpu wave 9 T8: and the cells the cut moved as cut, and what it was worked out with (a bounded run's next tells what changed from
	// them): nothing cut where nothing is painted or no road cuts, whatever the roads.
	TMap<FIntPoint, TArray<FIntPoint>> NowCutMoved;
	TSharedPtr<CSCity::FTerraceCutRunInfo> Taken;
	const uint32 RoadWork = TerraceRoadWork();
	if (RoadWork != 0u)
	{
		// CityEditGpu C3: the roads the run that came back not whole was started with, else the maps' once their mirrors have caught up.
		TSharedPtr<const CSCity::FTerraceCutRoads> Roads = OutlineRun && OutlineRun->Cut ? OutlineRun->Cut->Roads : TSharedPtr<const CSCity::FTerraceCutRoads>();
		if (!Roads)
		{
			TArray<CSCity::FTerraceCutNetIn> Nets;
			CutMaps(Nets);
			for (const CSCity::FTerraceCutNetIn& Net : Nets) Net.Map->CatchUpMirror();
			if (!TakeCutRoads(Nets, Roads)) Roads = CSCity::MakeTerraceCutRoads(Nets, LastRoads.Get());
		}
		if (Roads->NumRoads() > 0 && TerracePages.Num() > 0)
		{
			const FCSCityField_TerraceReader Reader(TerracePages);
			TArray<FIntPoint> Keys;
			TerracePages.GetKeys(Keys);
			CSCity::FTerraceCutTwinExtra Extra;
			const CSCity::FTerraceMoved Moved = CSCity::CutTerracesByRoads([&Reader](int32 X, int32 Y) { return Reader(X, Y); }, Keys, *Roads, double(TerraceStep), RoadWork, 0, &Extra);
			for (const TPair<FIntPoint, int16>& Pair : Moved) Now.FindOrAdd(CSCity::TerraceTileOf(Pair.Key, TileCells)).Add(Pair.Key, Pair.Value);
			for (const FIntPoint& Cell : Extra.CutMoved) NowCutMoved.FindOrAdd(CSCity::TerraceTileOf(Cell, TileCells)).Add(Cell);
		}
		Taken = MakeShared<CSCity::FTerraceCutRunInfo>();
		Taken->Roads = Roads;
		Taken->Step = double(TerraceStep);
	}
	CSCityField_CutDiff(CutCells, Now, TileCells, OutChanged, OutPages, &OutCells);
	CutCells = MoveTemp(Now);
	CutMovedCells = MoveTemp(NowCutMoved);
	CutTaken = Taken;
	// The GPU's table holds the GPU's last: let go, so that its next run compares every tile with no cell moved.
	if (CutTable) CutTable->Reset();
}

bool ACSCityFieldActor::BoundRoadRun(const TArray<FIntPoint>& Pool, const CSCity::FTerraceCutRoads& Roads, int32 TileCells, CSCity::FTerraceCutBound& Out) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_BoundRoadRun);
	// CityEditGpu wave 9 T8 (CSCityTerraceCut.h's "Bounded"): every page where the pages round what changed cannot be shown to come out as every
	// page's: switched off; a bounded run came back not whole just now; what the cut was last worked out with not known, or another step; the
	// cells the bound reads (the CPU's copy) not as the GPU has them (a stroke on, cells on their way back or not yet up); the roads that cut in
	// another order; then whatever the bound itself finds (BoundTerraceCut's why).
	const TCHAR* Why = nullptr;
	if (CVarCSCityTerraceRoadCutBound.GetValueOnAnyThread() == 0) Why = TEXT("switched off (CSCity.TerraceRoadCutBound 0)");
	else if (bRoadRunWhole) Why = TEXT("a bounded run came back not whole");
	else if (!CutTaken || CutTaken->Step != double(TerraceStep) || !CutTaken->Roads) Why = TEXT("what the cut was last worked out with is not known");
	else if (bStrokeOn || (TerraceGpu && (TerraceGpu->Pool.IsStroke() || TerraceGpu->HasCpuChanges()))) Why = TEXT("a stroke is on, or cells are not yet up");
	for (const TSharedRef<CSCity::FPageReadback>& Readback : Readbacks) if (!Why && Readback->Kind == CSCity::EPageKind::Terrace) Why = TEXT("cells are on their way back");
	// CityEditGpu wave 9 T8 (the measurement of 11-26): where no page's margins fit what a bounded stage may take (a level as small as
	// L_NCCornerTest's), no road's change can be bounded (the bound would give up early whatever the roads): told at once, the roads not compared,
	// worked out again only once the pages or the tiles' size are others (a sum of the pages' hashes; one that matched by chance would only work
	// over every page, which is always right).
	if (!Why)
	{
		uint64 Key = (uint64(uint32(Pool.Num())) << 32) ^ uint64(uint32(TileCells)) ^ 0x5DEECE66Dull;
		for (const FIntPoint& Page : Pool) Key += uint64(GetTypeHash(Page)) * 0x9E3779B97F4A7C15ull;
		if (Key != BoundFitKey)
		{
			BoundFitKey = Key;
			bBoundFits = CSCity::TerraceCutBoundFits(Pool, TileCells);
		}
		if (!bBoundFits) Why = TEXT("no page's margins fit the pages a bounded stage may take");
	}
	CSCity::FTerraceCutBoundIn In;
	// CityEditGpu C3: the road maps' strips that changed since (CSCityTerraceCut.h).
	TArray<FIntPoint> ChangedSlots;
	if (!Why)
	{
		TSet<FIntPoint> PoolPages;
		PoolPages.Append(Pool);
		if (!CSCity::ChangedRoadsBox(*CutTaken->Roads, Roads, PoolPages, In.Changed, &ChangedSlots)) Why = TEXT("the networks that cut are not those the cut was worked out with");
	}
	FString Reason;
	bool bOk = false;
	if (!Why)
	{
		In.Pages = Pool;
		In.OldRoads = CutTaken->Roads.Get();
		In.NewRoads = &Roads;
		In.ChangedSlots = ChangedSlots;
		In.TerraceStep = double(TerraceStep);
		In.TileCells = TileCells;
		// The CPU's copy of the cells, and the levels as painted of each page's cells the cut moved (as last worked out), made only once the bound
		// first asks for them: where it gives up early it reads neither (the measurement of 11-25, CSCityTerraceCut.h's "Bounded").
		TUniquePtr<FCSCityField_TerraceReader> Reader;
		auto CellAt = [this, &Reader](int32 X, int32 Y)
		{
			if (!Reader) Reader = MakeUnique<FCSCityField_TerraceReader>(TerracePages);
			return (*Reader)(X, Y);
		};
		TMap<FIntPoint, TArray<int16>> CutLevels;
		bool bCutLevels = false;
		auto CutLevelsIn = [this, &CellAt, &CutLevels, &bCutLevels](const FIntPoint& Page, TArray<int16>& OutLevels)
		{
			if (!bCutLevels)
			{
				bCutLevels = true;
				for (const TPair<FIntPoint, TArray<FIntPoint>>& Tile : CutMovedCells) for (const FIntPoint& Cell : Tile.Value) CutLevels.FindOrAdd(CSCityField_TerracePage(Cell.X, Cell.Y)).AddUnique(CellAt(Cell.X, Cell.Y));
			}
			if (const TArray<int16>* Found = CutLevels.Find(Page)) OutLevels.Append(*Found);
		};
		bOk = CSCity::BoundTerraceCut(CellAt, CutLevelsIn, In, Out, &Reason);
	}
	if (Why) Reason = Why;
	if (bOk) UE_LOG(LogCSRoadNet, Verbose, TEXT("%s: a road's change works the roads' cut out over %d of %d pages (%d levels closed over %d pages, %d tiles compared)"), *GetName(), Out.Pages.Num(), Pool.Num(), Out.Levels.Num(), Out.Closed, Out.Tiles.Num());
	if (!bOk) UE_LOG(LogCSRoadNet, Verbose, TEXT("%s: a road's change works the roads' cut out over every page (%d): %s"), *GetName(), Pool.Num(), *Reason);
	return bOk;
}

CSCity::FFieldResident& ACSCityFieldActor::FieldResident() const
{
	if (!FieldGpu) FieldGpu = MakeShared<CSCity::FFieldResident>();
	return *FieldGpu;
}

CSCity::FPagePool* ACSCityFieldActor::PoolOf(CSCity::EPageKind Kind) const
{
	switch (Kind)
	{
	case CSCity::EPageKind::Terrace: return &TerraceResident().Pool;
	case CSCity::EPageKind::Props: return &PropResident().Pool;
	case CSCity::EPageKind::Building: return &BuildingResident().Pool;
	case CSCity::EPageKind::Bitmap: return &BitmapResident().Pool;
	default: return &FieldResident().Pool;
	}
}

bool ACSCityFieldActor::WriteBox(CSCity::EPageKind Kind, const CSCity::FPageDab& Dab)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_WriteBox);
	// CityEditGpu G4: a stroke of one pass of its own (CSCityFieldGpu.h). A stroke on the pool (a box in the middle of one) ends first: its next
	// dab starts again from what it and the box wrote.
	CSCity::FPagePool& Pool = *PoolOf(Kind);
	if (Pool.IsStroke()) EndGpuStrokes();
	BeginGpuStroke(Kind);
	const bool bWrote = Kind == CSCity::EPageKind::Terrace ? TerraceResident().Dab(Dab) : Pool.Dab(Dab);
	if (bWrote)
	{
		if (const TSharedPtr<CSCity::FPageReadback> Readback = Pool.ReadStroke(Kind)) QueueReadback(Readback.ToSharedRef());
	}
	const TArray<FIntPoint> Written = Pool.EndStroke();
	if (Written.Num() > 0)
	{
		// The building bitmap has no copy for passes to publish again (nothing reads it yet: CSCityFieldBuildingBitmap.h).
		if (Kind == CSCity::EPageKind::Terrace) TerraceResident().Restroked(Written);
		else if (Kind == CSCity::EPageKind::Props) PropResident().Republish();
		else if (Kind == CSCity::EPageKind::Building) BuildingResident().Republish();
		else if (Kind == CSCity::EPageKind::Field) FieldResident().Republish();
	}
	if (!bWrote) return false;
	// The transaction it is in counts it as a change while its cells are on their way; once they are back, the box is done (FinishStroke).
	StrokeSerial++;
	if (!bStrokeOn) bStrokeEnding = true;
	return true;
}

void ACSCityFieldActor::FieldBox(const FBox2D& Box, int32 Layer, uint8 Mask, uint8 Value)
{
	if (!Box.bIsValid) return;
	Modify();
	// The cells the box's corners are in and all between, as the CPU's loop had them.
	CSCity::FPageDab Dab;
	Dab.Shape = CSCity::FPageDab::EShape::Box;
	Dab.First = FIntPoint(CSCityField_Cell(Box.Min.X), CSCityField_Cell(Box.Min.Y));
	Dab.Last = FIntPoint(CSCityField_Cell(Box.Max.X), CSCityField_Cell(Box.Max.Y));
	Dab.Layer = Layer;
	Dab.Mask = Mask;
	Dab.Value = Value;
	WriteBox(CSCity::EPageKind::Field, Dab);
	Changed(Box);
}

void ACSCityFieldActor::Fill(const FBox2D& Box, uint8 Mask, uint8 Value)
{
	FieldBox(Box, 0, Mask, Value);
}

void ACSCityFieldActor::FillHeights(const FBox2D& Box, int8 Value)
{
	// The heights and the building styles are layers of their own, a byte a cell (CSCityFieldGpu.h).
	FieldBox(Box, 2, 0xFF, uint8(Value));
}

void ACSCityFieldActor::FillStyles(const FBox2D& Box, uint8 Value)
{
	FieldBox(Box, 1, 0xFF, Value);
}

void ACSCityFieldActor::DropEmptyPages()
{
	// A layer or a page left with nothing goes.
	for (auto It = Pages.CreateIterator(); It; ++It)
	{
		bool bHeights = false;
		for (const int8 Height : It.Value().Heights)
		{
			bHeights = Height != 0;
			if (bHeights) break;
		}
		if (!bHeights) It.Value().Heights.Reset();
		bool bStyles = false;
		for (const uint8 Style : It.Value().Styles)
		{
			bStyles = Style != 0;
			if (bStyles) break;
		}
		if (!bStyles) It.Value().Styles.Reset();
		bool bAny = bHeights || bStyles;
		for (int32 Cell = 0; Cell < It.Value().Cells.Num() && !bAny; Cell++) bAny = It.Value().Cells[Cell] != 0;
		if (bAny) continue;
		// CityEditGpu G1: its entry on the GPU goes too.
		FieldResident().Touch(It.Key());
		It.RemoveCurrent();
	}
	NumPages = Pages.Num();
	CompactTerracePages();
}

int16 ACSCityFieldActor::TerraceCell(int32 X, int32 Y) const
{
	// CityEditGpu G4: a box's or a stroke's cells still on their way count.
	EnsureCpuCopy();
	return TerraceCellAsIs(X, Y);
}

int16 ACSCityFieldActor::TerraceCellAsIs(int32 X, int32 Y) const
{
	const FCSCityTerracePage* Page = TerracePages.Find(CSCityField_TerracePage(X, Y));
	if (!Page) return CSCity::TerraceNone;
	return Page->Cells.Num() > 0 ? Page->Cells[CSCityField_TerraceIndex(X, Y)] : Page->Uniform;
}

TFunction<int16(int32, int32)> ACSCityFieldActor::TerraceCellReader() const
{
	// CityEditGpu B4 (wave 4 W): the CPU's copy caught up, then only read (FCSCityField_TerraceReader).
	EnsureCpuCopy();
	const TSharedRef<FCSCityField_TerraceReader> Reader = MakeShared<FCSCityField_TerraceReader>(TerracePages);
	return [Reader](int32 X, int32 Y) { return (*Reader)(X, Y); };
}

int32 ACSCityFieldActor::TerraceTileCells() const
{
	// CityEditGpu B4 (wave 4 W): the ground's tile, the smallest of the networks' that write ground; without one, a network's own by default.
	// CityEditGpu wave 9 T8: a test's in place of them.
	if (TerraceTileCellsForTest > 0) return FMath::Max(TerraceTileCellsForTest, 64);
	double TileCm = 0.0;
	if (UWorld* InWorld = GetWorld())
	{
		for (const ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(InWorld))
		{
			if (!IsValid(Network) || !Network->bBatchBuildings || !Network->bBuildGround) continue;
			const double Cm = Network->GroundTileCmInUse();
			TileCm = TileCm > 0.0 ? FMath::Min(TileCm, Cm) : Cm;
		}
	}
	if (TileCm <= 0.0) TileCm = GetDefault<ACSRoadNetworkActor>()->GroundTileCmInUse();
	return FMath::Max(FMath::RoundToInt32(TileCm / CSCity::TerraceCellCm), 64);
}

int32 ACSCityFieldActor::TerraceTileCellsInUse(bool bNow) const
{
	if (bNow || TerraceTileCellsSeen <= 0 || TerraceTileCellsFrame != GFrameCounter)
	{
		TerraceTileCellsSeen = TerraceTileCells();
		TerraceTileCellsFrame = GFrameCounter;
	}
	return TerraceTileCellsSeen;
}

void ACSCityFieldActor::TerraceCellsWritten(const FIntPoint& First, const FIntPoint& Last)
{
	// CityEditGpu B4 (wave 5 X): every write counted, so that no run started before it is taken for the cells after it.
	TerraceWrites++;
	// CityEditGpu B4 (wave 4 W): before the first working out, or with every tile to be worked out anyway, nothing to note. A write over a great
	// many tiles (a fill from the roads over a city) has every tile worked out again.
	if (!TerraceTiles || bTerraceTilesAll) return;
	const int32 Cells = TerraceTiles->GetTileCells();
	const FIntPoint Low = CSCity::TerraceTileOf(First.ComponentMin(Last), Cells);
	const FIntPoint High = CSCity::TerraceTileOf(First.ComponentMax(Last), Cells);
	if (int64(High.X - Low.X + 1) * int64(High.Y - Low.Y + 1) > 4096)
	{
		bTerraceTilesAll = true;
		DirtyTerraceTiles.Reset();
		return;
	}
	for (int32 Y = Low.Y; Y <= High.Y; Y++) for (int32 X = Low.X; X <= High.X; X++) DirtyTerraceTiles.Add(FIntPoint(X, Y));
}

void ACSCityFieldActor::CompactTerracePages()
{
	// A page all one value keeps the value only; a page with no terrace goes. Its cells stay as they were, and so does its copy on the GPU.
	for (auto It = TerracePages.CreateIterator(); It; ++It)
	{
		FCSCityTerracePage& Page = It.Value();
		if (Page.Cells.Num() > 0)
		{
			bool bSame = true;
			for (int32 Cell = 1; Cell < Page.Cells.Num() && bSame; Cell++) bSame = Page.Cells[Cell] == Page.Cells[0];
			if (bSame)
			{
				Page.Uniform = Page.Cells[0];
				Page.Cells.Empty();
			}
		}
		if (Page.Cells.Num() == 0 && Page.Uniform == CSCity::TerraceNone)
		{
			// CityEditGpu G1: its entry on the GPU goes too.
			TerraceResident().Touch(It.Key());
			It.RemoveCurrent();
		}
	}
	NumTerracePages = TerracePages.Num();
}

CSCity::FTerraceResident& ACSCityFieldActor::TerraceResident() const
{
	if (!TerraceGpu) TerraceGpu = MakeShared<CSCity::FTerraceResident>();
	return *TerraceGpu;
}

void ACSCityFieldActor::TerracePagesReplaced()
{
	TerraceResident().TouchAll();
	// CityEditGpu G1: the 4 m field's pages too (a load, an undo or a clear puts them all back).
	FieldResident().TouchAll();
	// CityEditGpu B4 (wave 4 W): every terrace tile worked out again. Wave 5 X: a write of every cell, whose outlines the field's next tick has
	// the GPU work out (the pages written up from the CPU's copy first).
	bTerraceTilesAll = true;
	DirtyTerraceTiles.Reset();
	TerraceWrites++;
	if (!IsTemplate() && GetWorld()) StartFieldTicker();
}

TSharedPtr<CSCity::FTerraceFieldGpu> ACSCityFieldActor::GpuTerraces() const
{
	CSCity::FTerraceResident& Resident = TerraceResident();
	// CityEditGpu G1: while a stroke is on, the copy from before it as it was: nothing to catch up with or work out.
	if (Resident.Pool.IsStroke()) return Resident.Update(TerracePages, SquaredCells);
	EnsureCpuCopy();
	if (TerracePages.Num() == 0) return nullptr;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_GpuTerraces);
	// The cells squaring moves are the outlines': worked out first, marking the pages where they changed.
	TerraceChains();
	return Resident.Update(TerracePages, SquaredCells);
}

int16 ACSCityFieldActor::TerraceLevelOf(float TopCm) const
{
	return int16(FMath::Clamp(FMath::RoundToInt32(double(TopCm) / FMath::Max(double(TerraceStep), 1.0)), MIN_int16 + 1, MAX_int16));
}

void ACSCityFieldActor::TerraceBox(const FBox2D& Box, int16 Level)
{
	Modify();
	// CityEditGpu G4: a pass over the box's pages on the GPU (WriteBox): the cells whose middles lie in the box.
	CSCity::FPageDab Dab;
	Dab.Shape = CSCity::FPageDab::EShape::Box;
	Dab.First = FIntPoint(FMath::CeilToInt32(Box.Min.X / CSCity::TerraceCellCm - 0.5), FMath::CeilToInt32(Box.Min.Y / CSCity::TerraceCellCm - 0.5));
	Dab.Last = FIntPoint(FMath::FloorToInt32(Box.Max.X / CSCity::TerraceCellCm - 0.5), FMath::FloorToInt32(Box.Max.Y / CSCity::TerraceCellCm - 0.5));
	Dab.Mask = 0xFFFFu;
	Dab.Value = uint32(uint16(Level));
	// CityEditGpu B4 (wave 4 W): its cells' tiles worked out again once they are back.
	if (Dab.First.X <= Dab.Last.X && Dab.First.Y <= Dab.Last.Y) TerraceCellsWritten(Dab.First, Dab.Last);
	WriteBox(CSCity::EPageKind::Terrace, Dab);
}

void ACSCityFieldActor::SetTerraceInBox(FVector2D Min, FVector2D Max, float TopCm)
{
	const FBox2D Box(Min.ComponentMin(Max), Min.ComponentMax(Max));
	TerraceBox(Box, TerraceLevelOf(TopCm));
	Changed(Box);
}

void ACSCityFieldActor::SetTerraceInPolygon(const TArray<FVector2D>& Points, float TopCm)
{
	if (Points.Num() < 3) return;
	const FBox2D Box(Points);
	Modify();
	// CityEditGpu B4 (wave 4 W): a pass of its own on the GPU (WriteBox, CSCityFieldBrush.usf), no longer the CPU's loop: of the cells round the
	// polygon, those whose middles are inside it by how many of its sides a ray along +X crosses, in floats in cells from the first of them. Its
	// cells' tiles are worked out again once they are back.
	CSCity::FPageDab Dab;
	Dab.Shape = CSCity::FPageDab::EShape::Polygon;
	Dab.First = FIntPoint(CSCityField_TerraceCell(Box.Min.X), CSCityField_TerraceCell(Box.Min.Y));
	Dab.Last = FIntPoint(CSCityField_TerraceCell(Box.Max.X), CSCityField_TerraceCell(Box.Max.Y));
	for (const FVector2D& Point : Points) Dab.Points.Add(FVector2f(Point / CSCity::TerraceCellCm - FVector2D(Dab.First)));
	Dab.Mask = 0xFFFFu;
	Dab.Value = uint32(uint16(TerraceLevelOf(TopCm)));
	TerraceCellsWritten(Dab.First, Dab.Last);
	WriteBox(CSCity::EPageKind::Terrace, Dab);
	Changed(Box);
}

void ACSCityFieldActor::ClearTerraceInBox(FVector2D Min, FVector2D Max)
{
	const FBox2D Box(Min.ComponentMin(Max), Min.ComponentMax(Max));
	// No terrace on the CPU or the GPU (a box's or a stroke's still on its way counts): nothing to take off.
	if (TerracePages.Num() == 0 && (!TerraceGpu || (TerraceGpu->Pool.Entries.Num() == 0 && !TerraceGpu->Pool.IsStroke()))) return;
	TerraceBox(Box, CSCity::TerraceNone);
	Changed(Box);
}

bool ACSCityFieldActor::TerraceAt(FVector2D World, float& TopCm) const
{
	const int16 Level = SquaredTerraceCell(CSCityField_TerraceCell(World.X), CSCityField_TerraceCell(World.Y));
	TopCm = Level == CSCity::TerraceNone ? 0.0f : float(TerraceTop(Level));
	return Level != CSCity::TerraceNone;
}

void ACSCityFieldActor::TerracePageBoxes(TArray<FBox2D>& Out) const
{
	EnsureCpuCopy();
	Out.Reset(TerracePages.Num());
	for (const TPair<FIntPoint, FCSCityTerracePage>& Pair : TerracePages)
	{
		const FVector2D Min(Pair.Key.X * CSCityField_TerracePageCm, Pair.Key.Y * CSCityField_TerracePageCm);
		Out.Add(FBox2D(Min, Min + FVector2D(CSCityField_TerracePageCm)));
	}
}

int32 ACSCityFieldActor::FillEmptyTerraceCells(const FIntPoint& First, const FIntPoint& Size, TConstArrayView<int16> Levels)
{
	if (Size.X <= 0 || Size.Y <= 0 || Levels.Num() != Size.X * Size.Y) return 0;
	int32 Given = 0;
	for (const int16 Level : Levels) Given += Level != CSCity::TerraceNone ? 1 : 0;
	if (Given == 0) return 0;
	Modify();
	// CityEditGpu B4 (wave 4 W): a pass of its own on the GPU (WriteBox, CSCityFieldBrush.usf), no longer the CPU's loop: each cell given a level
	// takes it where it holds none when the pass runs; what is painted stays. Its cells' tiles are worked out again once they are back.
	CSCity::FPageDab Dab;
	Dab.Shape = CSCity::FPageDab::EShape::Fill;
	Dab.First = First;
	Dab.Last = First + Size - FIntPoint(1, 1);
	Dab.Fill = Levels;
	Dab.Mask = 0xFFFFu;
	TerraceCellsWritten(Dab.First, Dab.Last);
	if (!WriteBox(CSCity::EPageKind::Terrace, Dab)) return 0;
	Changed(FBox2D(FVector2D(First) * CSCity::TerraceCellCm, FVector2D(First + Size) * CSCity::TerraceCellCm));
	return Given;
}

bool ACSCityFieldActor::GroundHeightAt(const FVector2D& World, double& OutHeight) const
{
	UWorld* InWorld = GetWorld();
	if (!InWorld) return false;
	for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(InWorld)) if (Network->GroundHeightAt(World, OutHeight)) return true;
	return false;
}

bool ACSCityFieldActor::QueryGroundHeight(FVector2D World, float& HeightCm) const
{
	double Height = 0.0;
	const bool bFound = GroundHeightAt(World, Height);
	HeightCm = float(Height);
	return bFound;
}

void ACSCityFieldActor::BeginTerraceStroke(FVector World)
{
	// The ground where the stroke starts: the network's (terraces included, so a stroke on a terrace builds on it), else a terrace
	// already painted there, else the height the brush came down on.
	double Base = World.Z;
	float Top = 0.0f;
	if (!GroundHeightAt(FVector2D(World), Base) && TerraceAt(FVector2D(World), Top)) Base = Top;
	StrokeTerrace = BrushTerraceLevels == 0 ? CSCity::TerraceNone : int16(FMath::Clamp(FMath::RoundToInt32(Base / FMath::Max(double(TerraceStep), 1.0)) + BrushTerraceLevels, MIN_int16 + 1, MAX_int16));
	bStrokeTerrace = true;
}

void ACSCityFieldActor::TerraceOutlineStats(int32& Stretches, int32& Corners) const
{
	const TArray<CSCity::FTerraceChain>& Outlines = TerraceChains();
	Stretches = Outlines.Num();
	Corners = 0;
	for (const CSCity::FTerraceChain& Chain : Outlines) Corners += Chain.Points.Num();
}

const TArray<CSCity::FTerraceChain>& ACSCityFieldActor::TerraceChains() const
{
	// CityEditGpu G1: worked out from the CPU's copy, caught up with the GPU first.
	EnsureCpuCopy();
	if (!Chains) Chains = MakeShared<TArray<CSCity::FTerraceChain>>();
	// The terraces' revision they were worked out at, and in the lowest bit whether their sharp corners were cut square. CityEditGpu B4 (wave 4
	// W): and the tiles' size (at the top of CSCityFieldActor.h), another of which, or the squaring switched, makes the cache anew. Wave 5 X: and
	// in the next bit whether the GPU works them out, which, switched, makes the cache anew too. CityEditGpu wave 7 T7: and in the next two
	// what the roads' stage works out (the cut, CSCity.TerraceRoadCut; wave 8 T8: road squaring, CSCity.TerraceRoadSquare), the same.
	const bool bSquare = CVarCSCityTerraceSquareCorners.GetValueOnAnyThread() != 0;
	const bool bGpu = TerraceOutlinesOnGpu();
	// CityEditGpu C3: the next bit, whether the stage read the road maps, stays 0: they are all it reads (CSCityField_RoadKey).
	const uint32 RoadWork = CSCityField_RoadKey();
	const uint32 Wanted = (TerraceRevision << 5) | (RoadWork << 2) | (bGpu ? 2u : 0u) | (bSquare ? 1u : 0u);
	const bool bChanged = ChainsRevision != Wanted;
	const int32 TileCells = TerraceTileCellsInUse(bChanged);
	const bool bFresh = !TerraceTiles || TerraceTiles->GetTileCells() != TileCells || bTerraceTilesSquare != bSquare || bTerraceTilesGpu != bGpu || TerraceTilesRoadWork != RoadWork;
	if (!bChanged && !bFresh && !bCutStale) return *Chains;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_TerraceTiles);
	CSCity::FTerraceVectorSettings Settings;
	if (!bSquare) Settings.SharpDegrees = 0.0;
	// What there is to work out. CityEditGpu B4 (wave 5 X): with the GPU's on, the run for exactly that, landed (waited for if it has not, at the
	// top of CSCityFieldActor.h); null where none came back whole, or off the game thread, where nothing may wait for the GPU: the CPU's then.
	// CityEditGpu wave 7 T7: a road's change alone is work too (bCutStale).
	const uint8 Work = bFresh ? CSCityField_WorkFresh : bTerraceTilesAll ? CSCityField_WorkAll : (DirtyTerraceTiles.Num() > 0 || bCutStale) ? CSCityField_WorkDirty : CSCityField_WorkNone;
	// CityEditGpu wave 7 T7: a road's change alone (no terrace cell written) is never waited for: the run it starts lands when it is back (the
	// field's ticker, or a network asking IsReadbackPending, takes it), and what its cut changed is told then (GroundChanged); off the game
	// thread it is the game thread's. Until then, the outlines as they were.
	const bool bRoadOnly = Work == CSCityField_WorkDirty && DirtyTerraceTiles.Num() == 0;
	if (bRoadOnly && !IsInGameThread()) return *Chains;
	if (bRoadOnly && bGpu && !(OutlineRunFits(Work, TileCells, bSquare) && OutlineRun->bLanded))
	{
		KickOutlines();
		return *Chains;
	}
	// CityEditGpu wave 9 T8: a bounded run that came back not whole (CSCityTerraceCut.h's "Bounded": a region past its pages with a piece dropped,
	// a crossing's cut past its reach; or anything else) is let go of, the cut still stale: the next run works over every page, on the GPU, not
	// the CPU's twin over every page.
	if (bRoadOnly && bGpu && OutlineRun->Cut && OutlineRun->Cut->bBounded && !OutlineRun->Result.bOk)
	{
		BoundRunsDropped++;
		bRoadRunWhole = true;
		OutlineRun.Reset();
		KickOutlines();
		return *Chains;
	}
	CSCity::FTerraceTilesGpuResult* Gpu = bGpu && Work != CSCityField_WorkNone && IsInGameThread() ? LandedOutlines(Work, TileCells, bSquare) : nullptr;
	if (bGpu && Work != CSCityField_WorkNone && !Gpu) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: the terraces' outlines are worked out on the CPU: the GPU's could not be had"), *GetName());
	// CityEditGpu wave 7 T7: what the run kept of its cut stage (the run is let go below), the tiles whose cut cells came out different and the
	// pages of their cells, before and after.
	const TSharedPtr<CSCity::FTerraceCutRunInfo> CutInfo = Gpu && OutlineRun ? OutlineRun->Cut : nullptr;
	TSet<FIntPoint> CutChanged;
	TSet<FIntPoint> CutPages;
	// CityEditGpu wave 9 T8: and the cells whose level as cut changed (SquaredCells is made again at them).
	TSet<FIntPoint> CutCellsChanged;
	// The cells as painted, for the CPU's: through a table of the pages the tiles' threads only read. CityEditGpu wave 7 T7: the roads' cut over
	// them (worked out on the CPU first, on the game thread), a page of them at a time where it moved any.
	TUniquePtr<FCSCityField_TerraceReader> Reader;
	TMap<FIntPoint, TArray<int16>> CutView;
	if (!Gpu && Work != CSCityField_WorkNone)
	{
		Reader = MakeUnique<FCSCityField_TerraceReader>(TerracePages);
		if (IsInGameThread()) CutOnCpu(TileCells, CutChanged, CutPages, CutCellsChanged);
		for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Tile : CutCells)
		{
			for (const TPair<FIntPoint, int16>& Pair : Tile.Value)
			{
				const FIntPoint Page = CSCityField_TerracePage(Pair.Key.X, Pair.Key.Y);
				TArray<int16>* Cells = CutView.Find(Page);
				if (!Cells)
				{
					Cells = &CutView.Add(Page);
					Cells->SetNumUninitialized(CSCityField_TerracePageBytes);
					for (int32 I = 0; I < CSCityField_TerracePageBytes; I++) (*Cells)[I] = (*Reader)(Page.X * CSCity::TerracePageCells + (I & 127), Page.Y * CSCity::TerracePageCells + (I >> 7));
				}
				(*Cells)[CSCityField_TerraceIndex(Pair.Key.X, Pair.Key.Y)] = Pair.Value;
			}
		}
	}
	auto CellAt = [&Reader, &CutView](int32 X, int32 Y)
	{
		if (const TArray<int16>* Cells = CutView.Find(CSCityField_TerracePage(X, Y))) return (*Cells)[CSCityField_TerraceIndex(X, Y)];
		return (*Reader)(X, Y);
	};
	// What each tile to be worked out had before: its stretches' ends on its border, the pages of the cells it moved.
	TMap<FIntPoint, FCSCityField_TileBefore> Before;
	auto Keep = [this, &Before](const FIntPoint& Key)
	{
		const CSCity::FTerraceTile* Was = TerraceTiles->Find(Key);
		if (!Was || Before.Contains(Key)) return;
		FCSCityField_TileBefore& One = Before.Add(Key);
		CSCityField_TileEnds(Was, CSCity::TerraceTileBox(Key, TerraceTiles->GetTileCells()), One.Ends);
		for (const TPair<FIntPoint, int16>& Pair : Was->Moved)
		{
			One.MovedPages.Add(CSCityField_TerracePage(Pair.Key.X, Pair.Key.Y));
			One.MovedCells.Add(Pair.Key);
		}
	};
	// The tiles noted and the ring round them (Recompute), every tile (RecomputeAll: a load, an undo, a clear, a write over very many), or a new
	// cache of every tile; each saying which came out different. CityEditGpu B4 (wave 5 X): the GPU's tiles put in instead (Land), the same tiles.
	TArray<FIntPoint> Changed;
	if (bFresh)
	{
		TerraceTiles = MakeShared<CSCity::FTerraceTileCache>(TileCells);
		bTerraceTilesSquare = bSquare;
		bTerraceTilesGpu = bGpu;
		TerraceTilesRoadWork = RoadWork;
		if (Gpu) TerraceTiles->Land(Gpu->Tiles, MoveTemp(Gpu->Results), &Changed);
		else TerraceTiles->RecomputeAll(CellAt, CSCityField_PaintedTiles(TerracePages, TileCells), Settings, &Changed);
	}
	else if (bTerraceTilesAll)
	{
		for (const FIntPoint& Key : TerraceTiles->Keys()) Keep(Key);
		if (Gpu) TerraceTiles->Land(Gpu->Tiles, MoveTemp(Gpu->Results), &Changed);
		else TerraceTiles->RecomputeAll(CellAt, CSCityField_PaintedTiles(TerracePages, TileCells), Settings, &Changed);
	}
	else if (DirtyTerraceTiles.Num() > 0 || bCutStale)
	{
		// CityEditGpu wave 7 T7: and the tiles the cut changed (the GPU's run worked them out too, its extension; the CPU's below).
		if (Gpu) for (const FIntPoint& Key : Gpu->Tiles) Keep(Key);
		TSet<FIntPoint> Noted = DirtyTerraceTiles;
		if (!Gpu) Noted.Append(CutChanged);
		for (const FIntPoint& Key : Noted) for (int32 Y = -1; Y <= 1; Y++) for (int32 X = -1; X <= 1; X++) Keep(Key + FIntPoint(X, Y));
		if (Gpu) TerraceTiles->Land(Gpu->Tiles, MoveTemp(Gpu->Results), &Changed);
		else TerraceTiles->Recompute(CellAt, Noted.Array(), Settings, &Changed);
	}
	DirtyTerraceTiles.Reset();
	bTerraceTilesAll = false;
	// CityEditGpu wave 7 T7: the GPU's cut (its run's stage, CSCityTerraceCut.h): the tiles it read back take their cut cells (a run of every
	// tile, all of them); the tiles it found changed, and those whose neighbourhoods the run worked out, committed to its table; the tiles
	// compared only for their slot let go. A run with no stage cut nothing (no road cuts, nothing painted on the GPU). CityEditGpu wave 8 T8:
	// what changed told cell by cell (CSCityField_CutDiff), so that a run of every tile, or into a new cache, that moves the same cells tells
	// nothing.
	if (Gpu)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_TakeCut);
		// CityEditGpu wave 9 T8 (the measurement of 11-25): a run that merges (a road's change alone, a write's: the tiles it read back taken, the
		// others as they were) keeps aside only the tiles it read back as they were, and tells what changed by those (CSCityField_CutDiffTile);
		// any other takes every tile anew and compares every cut cell (a new cache may have tiles of another size).
		const bool bMerge = Gpu->bCut && Gpu->Cut && CutInfo && Work == CSCityField_WorkDirty;
		TMap<FIntPoint, TMap<FIntPoint, int16>> CutBefore;
		if (!bMerge)
		{
			CutBefore = MoveTemp(CutCells);
			CutCells.Reset();
			CutMovedCells.Reset();
		}
		// CityEditGpu wave 9 T8: what the cut is of now (a bounded run's next tells what changed from it); not known with no stage.
		CutTaken = Gpu->bCut && Gpu->Cut ? CutInfo : TSharedPtr<CSCity::FTerraceCutRunInfo>();
		// CityEditGpu C3: not known where the stage read a road map at another serial than the run took the maps' roads at (CSCityTerraceCut.h).
		if (CutTaken && CutTaken->Roads)
		{
			const TArray<CSCity::FTerraceCutRoadsNet>& Nets = CutTaken->Roads->Nets;
			bool bSame = Nets.Num() == Gpu->Cut->MapSerials.Num();
			for (int32 M = 0; bSame && M < Nets.Num(); M++) bSame = Nets[M].Serial == Gpu->Cut->MapSerials[M];
			if (!bSame) CutTaken->Roads.Reset();
		}
		// And a run that went without them (a mirror behind, the wait given up) takes them now where the networks' maps are still at the serials
		// its stage read and their mirrors have caught up (a mirror is its map's records bit for bit): the next road's change is then told what
		// changed from them, not worked over every page again.
		if (CutTaken && !CutTaken->Roads && TerraceRoadWork() != 0u)
		{
			TArray<CSCity::FTerraceCutNetIn> Nets;
			CutMaps(Nets);
			bool bAt = Nets.Num() == Gpu->Cut->MapSerials.Num();
			for (int32 M = 0; bAt && M < Nets.Num(); M++) bAt = Nets[M].Map->GetSerial() == Gpu->Cut->MapSerials[M];
			TSharedPtr<const CSCity::FTerraceCutRoads> Now;
			if (bAt && TakeCutRoads(Nets, Now)) CutTaken->Roads = Now;
		}
		if (Gpu->bCut && Gpu->Cut && CutInfo)
		{
			CSCity::FTerraceCutResult& Cut = *Gpu->Cut;
			for (TPair<FIntPoint, CSCity::FTerraceMoved>& Pair : Cut.Cells)
			{
				// CityEditGpu wave 9 T8: and the cells the cut moved as cut, kept by tile as these are.
				if (TArray<FIntPoint>* Moved = Cut.CutMoved.Find(Pair.Key)) CutMovedCells.Add(Pair.Key, MoveTemp(*Moved));
				else CutMovedCells.Remove(Pair.Key);
				if (TMap<FIntPoint, int16>* Was = bMerge ? CutCells.Find(Pair.Key) : nullptr) CutBefore.Add(Pair.Key, MoveTemp(*Was));
				if (Pair.Value.Num() > 0) CutCells.Add(Pair.Key, MoveTemp(Pair.Value));
				else CutCells.Remove(Pair.Key);
			}
			if (CutInfo->bBounded) BoundRunsTaken++;
			TSet<FIntPoint> Moved;
			Moved.Append(Cut.Changed);
			TArray<int32> Commits;
			for (int32 C = 0; C < CutInfo->Candidates.Num(); C++)
			{
				const FIntPoint& Key = CutInfo->Candidates[C].Key;
				if (CutInfo->bAllNoted || CutInfo->Noted.Contains(Key) || Moved.Contains(Key)) Commits.Add(C);
			}
			if (CutTable)
			{
				CSCity::CommitTerraceCut(*CutTable, CutInfo->Generation, Cut, CutInfo->Candidates, Commits);
				for (const FIntPoint& Key : CutInfo->OffPages) CutTable->Release(Key);
			}
			if (bMerge) for (const TPair<FIntPoint, CSCity::FTerraceMoved>& Pair : Cut.Cells) CSCityField_CutDiffTile(CutBefore.Find(Pair.Key), CutCells.Find(Pair.Key), TileCells, CutChanged, CutPages, CutCellsChanged);
		}
		if (!bMerge) CSCityField_CutDiff(CutBefore, CutCells, TileCells, CutChanged, CutPages, &CutCellsChanged);
	}
	// The cut is as the cells are now, and as the roads were when the run started (CityEditGpu wave 8 T8: a road changed since, and the next run,
	// started once this one is taken, takes the roads as they are then), or as they are now (the CPU's).
	bCutStale = Gpu && OutlineRun && OutlineRun->RoadWrites != RoadWrites;
	// CityEditGpu B4 (wave 5 X): the run taken (or worked out without it): the next is the next write's.
	OutlineRun.Reset();
	// CityEditGpu wave 9 T8 (the measurement of 11-25): every tile's outlines put together again only where a tile's came out different (the
	// cache is as it was otherwise: the same chains).
	if (bFresh || Changed.Num() > 0)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_AllChains);
		*Chains = TerraceTiles->AllChains();
	}

	// The cells squaring moved, the tiles' (a later tile's over an earlier's); on the GPU the pages of those a tile that came out different moves
	// now or moved before are written again (every one's of a new cache). CityEditGpu wave 7 T7: under them the cells the roads' cut moved
	// (squaring works from the cells as cut), and the pages of those that changed written again too.
	TSet<FIntPoint> MovedPages = CutPages;
	for (const FIntPoint& Key : Changed)
	{
		if (const FCSCityField_TileBefore* Was = Before.Find(Key)) MovedPages.Append(Was->MovedPages);
		if (const CSCity::FTerraceTile* Now = TerraceTiles->Find(Key)) for (const TPair<FIntPoint, int16>& Pair : Now->Moved) MovedPages.Add(CSCityField_TerracePage(Pair.Key.X, Pair.Key.Y));
	}
	// CityEditGpu wave 9 T8 (the measurements of 11-25 and 11-26): SquaredCells made again only at the cells that can have changed (those whose
	// level as cut changed, and those a tile that came out different moves now or moved before), all at once only for a new cache or where those
	// are very many: the same as made all at once (CSCityField_SquaredCell; SquaredCellsWholeForTest), since nothing else writes it.
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_SquaredCells);
		TSet<FIntPoint> Cells = MoveTemp(CutCellsChanged);
		for (const FIntPoint& Key : Changed)
		{
			if (const FCSCityField_TileBefore* Was = Before.Find(Key)) Cells.Append(Was->MovedCells);
			if (const CSCity::FTerraceTile* Now = TerraceTiles->Find(Key)) for (const TPair<FIntPoint, int16>& Pair : Now->Moved) Cells.Add(Pair.Key);
		}
		// A cell made again looks at some fifty maps' entries, a cell of all at once at two: all at once where the cells are past a sixteenth of
		// those SquaredCells holds.
		int64 Held = 4096;
		for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Pair : SquaredCells) Held += Pair.Value.Num();
		if (bFresh || int64(Cells.Num()) * 16 > Held)
		{
			TMap<FIntPoint, TMap<FIntPoint, int16>> Squared = CSCityField_SquaredAll(CutCells, *TerraceTiles);
			if (bFresh)
			{
				for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Pair : SquaredCells) MovedPages.Add(Pair.Key);
				for (const TPair<FIntPoint, TMap<FIntPoint, int16>>& Pair : Squared) MovedPages.Add(Pair.Key);
			}
			SquaredCells = MoveTemp(Squared);
		}
		else for (const FIntPoint& Cell : Cells) CSCityField_SquaredCell(Cell, CutCells, *TerraceTiles, SquaredCells);
	}
	for (const FIntPoint& Page : MovedPages) TerraceResident().TouchMoved(Page);
	// CityEditGpu G3: the outlines' revision (TerraceOutlineRevision); the road networks' fingerprints find what came out different.
	Vectorizations++;
	ChainsRevision = Wanted;

	// The log (TerraceTilesChangedSince): a new cache or another step, the floor at this revision; else the tiles that came out different, and
	// each tile across a crossing of one whose end there is not as it was (the ground's edges there take their ways from it).
	if (bFresh || bTerraceLogAll)
	{
		TerraceTileLog.Reset();
		TerraceLogFloor = Vectorizations;
		bTerraceLogAll = false;
		bMapLinesAll = true;
	}
	else
	{
		const int32 Cells = TerraceTiles->GetTileCells();
		TSet<FIntPoint> Logged;
		Logged.Append(Changed);
		// CityEditGpu wave 7 T7: and those whose cut cells changed (the ground reads them), their outlines changed or not.
		Logged.Append(CutChanged);
		for (const FIntPoint& Key : Changed)
		{
			TArray<FCSCityField_TileEnd> After;
			CSCityField_TileEnds(TerraceTiles->Find(Key), CSCity::TerraceTileBox(Key, Cells), After);
			const FCSCityField_TileBefore* Was = Before.Find(Key);
			auto Across = [&Logged, &Key, Cells](const FCSCityField_TileEnd& End)
			{
				for (int32 Y = -1; Y <= 1; Y++)
				{
					for (int32 X = -1; X <= 1; X++)
					{
						const FIntPoint Other = Key + FIntPoint(X, Y);
						const FBox2D Box = CSCity::TerraceTileBox(Other, Cells);
						if ((X != 0 || Y != 0) && End.At.X >= Box.Min.X && End.At.X <= Box.Max.X && End.At.Y >= Box.Min.Y && End.At.Y <= Box.Max.Y) Logged.Add(Other);
					}
				}
			};
			for (const FCSCityField_TileEnd& End : After) if (!Was || !Was->Ends.Contains(End)) Across(End);
			if (Was) for (const FCSCityField_TileEnd& End : Was->Ends) if (!After.Contains(End)) Across(End);
		}
		for (const FIntPoint& Key : Logged) TerraceTileLog.Emplace(Vectorizations, Key);
		// The last 64 revisions kept.
		if (Vectorizations > 64 && TerraceLogFloor < Vectorizations - 64)
		{
			TerraceLogFloor = Vectorizations - 64;
			TerraceTileLog.RemoveAll([Floor = TerraceLogFloor](const TPair<uint32, FIntPoint>& Entry) { return Entry.Key <= Floor; });
		}
	}
	// The map's lines of the tiles that came out different made again (MapOutlineLines).
	MapLinesStale.Append(Changed);
	// CityEditGpu wave 7 T7: whatever stands where the cut changed is told on the field's next tick (GroundChanged; not from here, which the
	// networks' own writes call).
	for (const FIntPoint& Key : CutChanged) CutChangedBox += CSCity::TerraceTileBox(Key, TerraceTiles->GetTileCells());
	if (CutChangedBox.bIsValid && IsInGameThread()) const_cast<ACSCityFieldActor*>(this)->StartFieldTicker();
	if (CutChanged.Num() > 0) UE_LOG(LogCSRoadNet, Log, TEXT("%s: the roads' cut changed the cells of %d terrace tiles (%d tiles cut now, %s)"), *GetName(), CutChanged.Num(), CutCells.Num(), Gpu ? TEXT("the GPU's") : TEXT("the CPU's"));
	return *Chains;
}

uint8 ACSCityFieldActor::OutlineWork(int32& OutTileCells, bool& bOutSquare) const
{
	// CityEditGpu B4 (wave 5 X): what TerraceChains would work out now (its own test), with the tiles' size as looked at this frame.
	bOutSquare = CVarCSCityTerraceSquareCorners.GetValueOnAnyThread() != 0;
	OutTileCells = TerraceTileCellsInUse(false);
	const bool bGpu = TerraceOutlinesOnGpu();
	if (!TerraceTiles || TerraceTiles->GetTileCells() != OutTileCells || bTerraceTilesSquare != bOutSquare || bTerraceTilesGpu != bGpu || TerraceTilesRoadWork != CSCityField_RoadKey())
	{
		// A new cache: nothing to wait for where nothing is painted and none was kept (it comes out empty at once).
		const bool bPainted = TerracePages.Num() > 0 || (TerraceGpu && (TerraceGpu->Pool.Entries.Num() > 0 || TerraceGpu->Pool.IsStroke()));
		return TerraceTiles || bPainted ? CSCityField_WorkFresh : CSCityField_WorkNone;
	}
	if (bTerraceTilesAll) return CSCityField_WorkAll;
	// CityEditGpu wave 7 T7: a road's change alone too (the tiles its cut changes are the run's to find).
	return DirtyTerraceTiles.Num() > 0 || bCutStale ? CSCityField_WorkDirty : CSCityField_WorkNone;
}

bool ACSCityFieldActor::OutlineRunFits(uint8 Work, int32 TileCells, bool bSquare) const
{
	return OutlineRun && OutlineRun->Writes == TerraceWrites && OutlineRun->Work == Work && OutlineRun->TileCells == TileCells && OutlineRun->bSquare == bSquare
		&& (Work == CSCityField_WorkFresh || OutlineRun->Cache == TerraceTiles.Get());
}

void ACSCityFieldActor::StartOutlineRun(uint8 Work, int32 TileCells, bool bSquare) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_StartOutlines);
	// The last run does not fit: let go of (it lands to nothing), so that nothing below waits for it.
	OutlineRun.Reset();
	// CityEditGpu C3 (CSCityTerraceCut.h): the road maps that cut, and their roads as their mirrors have them now, once caught up. A road's change
	// alone waits for that (the field's ticker asks again next frame), RoadRunWaitSeconds at the most, then goes on without (every page); and
	// is no run where nothing changed near a painted page since the cut was last worked out (a ground write's notice, a test's).
	const bool bRoadsOfMaps = TerraceRoadWork() != 0u;
	TArray<CSCity::FTerraceCutNetIn> MapNets;
	TSharedPtr<const CSCity::FTerraceCutRoads> MapRoads;
	if (bRoadsOfMaps)
	{
		const bool bRoadChangeAlone = Work == CSCityField_WorkDirty && DirtyTerraceTiles.Num() == 0;
		CutMaps(MapNets);
		const bool bCaughtUp = TakeCutRoads(MapNets, MapRoads);
		if (bRoadChangeAlone && !bCaughtUp)
		{
			const double Now = FPlatformTime::Seconds();
			if (RoadRunWaitSince == 0.0) RoadRunWaitSince = Now;
			if (Now - RoadRunWaitSince < (RoadRunWaitSecondsForTest >= 0.0 ? RoadRunWaitSecondsForTest : CSCity::TerraceCut::RoadRunWaitSeconds)) return;
		}
		RoadRunWaitSince = 0.0;
		if (bRoadChangeAlone && MapRoads && CutTaken && CutTaken->Roads && CutTaken->Step == double(TerraceStep))
		{
			TSet<FIntPoint> PoolPages;
			PoolPages.Append(TerraceResident().Pool.ViewedPages());
			FBox2D Changed(ForceInit);
			if (CSCity::ChangedRoadsBox(*CutTaken->Roads, *MapRoads, PoolPages, Changed) && !Changed.bIsValid)
			{
				CutTaken->Roads = MapRoads;
				bCutStale = false;
				return;
			}
		}
	}
	CSCity::FTerraceResident& Resident = TerraceResident();
	// What changed on the CPU (a load, an undo, a clear) written up first, the CPU's copy caught up; in the middle of a stroke there is none (its
	// first dab wrote it up), and its slots are read as its pages'.
	if (!Resident.Pool.IsStroke() && Resident.HasCpuChanges())
	{
		EnsureCpuCopy();
		Resident.Sync(TerracePages);
	}
	// Its tiles, Recompute's and RecomputeAll's: those noted and the ring round them; or every tile over a page as the GPU has it and the ring
	// round them, with those kept (which come out empty, and go, where nothing is painted any more).
	TArray<FIntPoint> Tiles;
	if (Work == CSCityField_WorkDirty) Tiles = CSCity::TerraceTilesGpu::RunTiles(DirtyTerraceTiles.Array());
	else
	{
		TSet<FIntPoint> Round;
		for (const FIntPoint& Page : Resident.Pool.ViewedPages())
		{
			const FIntPoint First = Page * CSCity::TerracePageCells;
			const FIntPoint Low = CSCity::TerraceTileOf(First, TileCells) - FIntPoint(1, 1);
			const FIntPoint High = CSCity::TerraceTileOf(First + FIntPoint(CSCity::TerracePageCells - 1, CSCity::TerracePageCells - 1), TileCells) + FIntPoint(1, 1);
			for (int32 Y = Low.Y; Y <= High.Y; Y++) for (int32 X = Low.X; X <= High.X; X++) Round.Add(FIntPoint(X, Y));
		}
		if (Work == CSCityField_WorkAll && TerraceTiles) Round.Append(TerraceTiles->Keys());
		Tiles = Round.Array();
	}
	const TSharedPtr<CSCity::FTerraceOutlineRun> Run = MakeShared<CSCity::FTerraceOutlineRun>();
	Run->Serial = ++OutlineSerial;
	Run->Writes = TerraceWrites;
	Run->RoadWrites = RoadWrites;
	Run->Work = Work;
	Run->TileCells = TileCells;
	Run->bSquare = bSquare;
	Run->Cache = Work == CSCityField_WorkFresh ? nullptr : TerraceTiles.Get();
	// CityEditGpu wave 7 T7: a road's change alone (no tile noted).
	Run->bRoadOnly = Work == CSCityField_WorkDirty && DirtyTerraceTiles.Num() == 0;
	OutlineRun = Run;
	CSCity::FTerraceVectorSettings Settings;
	if (!bSquare) Settings.SharpDegrees = 0.0;
	CSCity::FTerraceTilesGpuPages Painted;
	Painted.Gpu = Resident.PaintedCopy();
	// Nothing painted on the GPU: every tile comes out empty, now.
	if (!Painted.Gpu)
	{
		Run->Result.Tiles = Tiles;
		Run->Result.Results.SetNum(Tiles.Num());
		Run->Result.bOk = true;
		Run->bLanded = true;
		return;
	}
	const TWeakObjectPtr<ACSCityFieldActor> Weak(const_cast<ACSCityFieldActor*>(this));
	auto Landed = [Weak, Serial = Run->Serial](CSCity::FTerraceTilesGpuResult&& Result)
	{
		if (ACSCityFieldActor* Field = Weak.Get()) Field->OutlinesLanded(Serial, MoveTemp(Result));
	};
	// CityEditGpu wave 7 T7: the cut stage at its head (CSCityTerraceCut.h) where roads cut terraces and there is anything to cut or to put back:
	// every page the GPU has as painted, the roads that cut, each terrace tile over a page and each with a slot in the table compared (row by row),
	// those the run works out read back. A new cache makes a new table.
	TSharedPtr<CSCity::FTerraceCutStage> Stage;
	if (const uint32 RoadWork = TerraceRoadWork())
	{
		// CityEditGpu C3: the road maps (above).
		int32 NumMapRoads = 0;
		for (const CSCity::FTerraceCutNetIn& Net : MapNets) NumMapRoads += Net.Map->NumRoads();
		if (NumMapRoads > 0 || CutCells.Num() > 0)
		{
			if (!CutTable || Work == CSCityField_WorkFresh) CutTable = MakeShared<CSCity::FTerraceCutTable>();
			CSCity::FTerraceCutStageDesc Desc;
			Desc.Pages = Resident.Pool.ViewedPages();
			for (const CSCity::FTerraceCutNetIn& Net : MapNets) Desc.Maps.Add({ Net.Map->GetData(), Net.Map->GetSerial(), Net.Map->NumRoads() });
			Desc.Work = RoadWork;
			Desc.TerraceStep = double(TerraceStep);
			Desc.TileCells = TileCells;
			TSet<FIntPoint> Over;
			for (const FIntPoint& Page : Desc.Pages)
			{
				const FIntPoint Low = CSCity::TerraceTileOf(Page * CSCity::TerracePageCells, TileCells);
				const FIntPoint High = CSCity::TerraceTileOf(Page * CSCity::TerracePageCells + FIntPoint(CSCity::TerracePageCells - 1, CSCity::TerracePageCells - 1), TileCells);
				for (int32 Y = Low.Y; Y <= High.Y; Y++) for (int32 X = Low.X; X <= High.X; X++) Over.Add(FIntPoint(X, Y));
			}
			// CityEditGpu wave 9 T8: a road's change alone over the pages round what changed where that comes out as every page's would
			// (CSCityTerraceCut.h's "Bounded"): its layout's pages, a reach to keep to, and of the tiles over a page those round what changed
			// compared; the others are as the table has them.
			CSCity::FTerraceCutBound Bound;
			const bool bBounded = Run->bRoadOnly && MapRoads.IsValid() && BoundRoadRun(Desc.Pages, *MapRoads, TileCells, Bound);
			TSet<FIntPoint> Near;
			if (bBounded)
			{
				Near.Append(Bound.Tiles);
				Desc.Pages = MoveTemp(Bound.Pages);
				Desc.ReachLimit = CSCity::TerraceCut::BoundReach;
				BoundRunsStarted++;
			}
			// A stage over every page: the next road's change may be bounded again.
			if (!bBounded) bRoadRunWhole = false;
			const TSharedRef<CSCity::FTerraceCutRunInfo> Info = MakeShared<CSCity::FTerraceCutRunInfo>();
			Info->Roads = MapRoads;
			Info->Step = double(TerraceStep);
			Info->bBounded = bBounded;
			TArray<FIntPoint> Keys;
			for (const FIntPoint& Key : Over) if (!bBounded || Near.Contains(Key)) Keys.Add(Key);
			// The slots of tiles off every painted page (written over since) compared and let go of; the slots of the tiles over a page a bounded
			// stage does not compare kept as they are.
			TArray<FIntPoint> Slotted;
			CutTable->Keys(Slotted);
			for (const FIntPoint& Key : Slotted)
			{
				if (Over.Contains(Key)) continue;
				Keys.Add(Key);
				Info->OffPages.Add(Key);
			}
			Keys.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
			TSet<FIntPoint> Worked;
			Worked.Append(Tiles);
			for (const FIntPoint& Key : Keys)
			{
				bool bFreshSlot = true;
				const int32 Slot = CutTable->Acquire(Key, bFreshSlot);
				// CityEditGpu wave 9 T8: a fresh slot compares with no cell moved: a tile the field has cells of the cut for (the CPU's twin's, after
				// the table was let go) is read back too, so that a tile whose cut is gone since is not left with them.
				const bool bKept = bFreshSlot && (CutCells.Contains(Key) || CutMovedCells.Contains(Key));
				Desc.Candidates.Add({ Key, Slot, bFreshSlot, Worked.Contains(Key) || bKept });
			}
			Desc.Table = CutTable->Gpu;
			Desc.TableSlots = uint32(CutTable->Capacity());
			Info->Candidates = Desc.Candidates;
			Info->bAllNoted = Work != CSCityField_WorkDirty;
			if (!Info->bAllNoted) Info->Noted = DirtyTerraceTiles;
			Info->Generation = CutTable->Generation();
			Run->Cut = Info;
			Stage = MakeShared<CSCity::FTerraceCutStage>(MoveTemp(Desc));
		}
	}
	if (Stage) Run->Run = CSCity::StartTerraceTilesGpuCut(MoveTemp(Painted), Tiles, TSet<FIntPoint>(Run->Cut->Noted), Run->Cut->bAllNoted, Stage, TileCells, Settings, MoveTemp(Landed));
	else Run->Run = CSCity::StartTerraceTilesGpuExact(MoveTemp(Painted), Tiles, TileCells, Settings, MoveTemp(Landed));
	// The field's ticker draws the map again once it is back.
	const_cast<ACSCityFieldActor*>(this)->StartFieldTicker();
}

void ACSCityFieldActor::KickOutlines() const
{
	if (!IsInGameThread() || bStrokeOn || !TerraceOutlinesOnGpu()) return;
	int32 TileCells = 0;
	bool bSquare = true;
	const uint8 Work = OutlineWork(TileCells, bSquare);
	if (Work == CSCityField_WorkNone || OutlineRunFits(Work, TileCells, bSquare)) return;
	StartOutlineRun(Work, TileCells, bSquare);
}

bool ACSCityFieldActor::OutlinesWaited() const
{
	if (!TerraceOutlinesOnGpu()) return false;
	int32 TileCells = 0;
	bool bSquare = true;
	const uint8 Work = OutlineWork(TileCells, bSquare);
	return Work != CSCityField_WorkNone && !(OutlineRunFits(Work, TileCells, bSquare) && OutlineRun->bLanded);
}

bool ACSCityFieldActor::OutlineRunPending() const
{
	// CityEditGpu wave 7 T7: not a road's change alone: the networks go on with the cells as they were (no read of theirs waits for it), and
	// are told what its cut changed once it lands (GroundChanged).
	return OutlineRun && !OutlineRun->bLanded && OutlineRun->Writes == TerraceWrites && !OutlineRun->bRoadOnly;
}

CSCity::FTerraceTilesGpuResult* ACSCityFieldActor::LandedOutlines(uint8 Work, int32 TileCells, bool bSquare) const
{
	if (!OutlineRunFits(Work, TileCells, bSquare)) StartOutlineRun(Work, TileCells, bSquare);
	if (!OutlineRun) return nullptr;
	// A reader that cannot wait for it: the GPU idle, then its readback (as EnsureCpuCopy's wait for the pages).
	if (!OutlineRun->bLanded && OutlineRun->Run)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_WaitOutlines);
		OutlineRun->Run->Wait();
	}
	return OutlineRun && OutlineRun->bLanded && OutlineRun->Result.bOk ? &OutlineRun->Result : nullptr;
}

void ACSCityFieldActor::OutlinesLanded(uint32 Serial, CSCity::FTerraceTilesGpuResult&& Result)
{
	// One started before the last, or one TerraceChains no longer waits for: let go.
	if (!OutlineRun || OutlineRun->Serial != Serial) return;
	// CityEditGpu wave 9 T8: a bounded run not whole is run again over every page (TerraceChains), not worked out on the CPU: no warning.
	const bool bBounded = OutlineRun->Cut && OutlineRun->Cut->bBounded;
	if (!Result.bOk && bBounded) UE_LOG(LogCSRoadNet, Log, TEXT("%s: a bounded run of the roads' cut did not come back whole (cut flags %u): the next runs over every page"), *GetName(), Result.Cut ? Result.Cut->Flags : 0u);
	if (!Result.bOk && !bBounded) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: the terraces' outlines of %d tiles did not come back whole from the GPU (flags %u, %d runs): the CPU works them out"), *GetName(), Result.Tiles.Num(), Result.Flags, Result.Runs);
	OutlineRun->Result = MoveTemp(Result);
	OutlineRun->bLanded = true;
}

void ACSCityFieldActor::StartFieldTicker()
{
	if (ReadbackTicker.IsValid() || IsTemplate()) return;
	ReadbackTicker = FTSTicker::GetCoreTicker().AddTicker(TEXT("CSCityFieldReadbacks"), 0.0f, [Field = TWeakObjectPtr<ACSCityFieldActor>(this)](float)
	{
		return Field.IsValid() && Field->PollReadbacks();
	});
}

void ACSCityFieldActor::LandOutlines() const
{
	if (IsInGameThread() && OutlineRun && !OutlineRun->bLanded && OutlineRun->Run) OutlineRun->Run->Poll();
}

void ACSCityFieldActor::PollOutlines()
{
	// CityEditGpu B4 (wave 5 X): the GPU's outlines started if they are wanted (a box tool's, a load's: several writes in a frame make one run),
	// landed once back, and the map drawn again then if it drew the lines from before them.
	KickOutlines();
	LandOutlines();
	// CityEditGpu wave 7 T7: the cut a road's change alone calls for, taken once its run is back (nothing else need ask for it: the networks go
	// on), on the CPU at once without the GPU's; then whatever stands where the cut changed told (GroundChanged).
	if (bCutStale && !bStrokeOn)
	{
		int32 Cells = 0;
		bool bSquare = true;
		const uint8 Work = OutlineWork(Cells, bSquare);
		if (!TerraceOutlinesOnGpu() || (Work != CSCityField_WorkNone && OutlineRunFits(Work, Cells, bSquare) && OutlineRun->bLanded)) TerraceChains();
	}
	if (CutChangedBox.bIsValid)
	{
		const FBox2D Box = CutChangedBox;
		CutChangedBox = FBox2D(ForceInit);
		RedrawMap();
		UE_LOG(LogCSRoadNet, Log, TEXT("%s: the roads' cut told to what stands over (%.0f, %.0f)-(%.0f, %.0f)"), *GetName(), Box.Min.X, Box.Min.Y, Box.Max.X, Box.Max.Y);
		GroundChanged(GetWorld(), Box.ExpandBy(CSCityField_CellCm));
	}
	if (!bMapLinesWaited || OutlinesWaited()) return;
	bMapLinesWaited = false;
	RedrawMap();
}

bool ACSCityFieldActor::TerraceTilesChangedSince(uint32 Since, TArray<FIntPoint>& OutTiles, int32& OutTileCells) const
{
	OutTiles.Reset();
	OutTileCells = TerraceTiles ? TerraceTiles->GetTileCells() : TerraceTileCellsInUse(false);
	if (!TerraceTiles || Since < TerraceLogFloor || Since > Vectorizations) return false;
	TSet<FIntPoint> Tiles;
	for (const TPair<uint32, FIntPoint>& Entry : TerraceTileLog) if (Entry.Key > Since) Tiles.Add(Entry.Value);
	OutTiles = Tiles.Array();
	OutTiles.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	return true;
}

int16 ACSCityFieldActor::SquaredTerraceCell(int32 X, int32 Y) const
{
	TerraceChains();
	const TMap<FIntPoint, int16>* Page = SquaredCells.Find(CSCityField_TerracePage(X, Y));
	const int16* Found = Page ? Page->Find(FIntPoint(X, Y)) : nullptr;
	return Found ? *Found : TerraceCellAsIs(X, Y);
}

void ACSCityFieldActor::TerraceSharpCorners(int32& AsPainted, int32& AsBuilt) const
{
	// CityEditGpu B4 (wave 4 W): on the tiles' outlines as the ground has them (stitched across the tiles' crossings, no angle at a contact:
	// CountSharpTerraceCornersTiled), and as painted from tiles of the same size worked out anew without squaring.
	AsBuilt = CSCity::CountSharpTerraceCornersTiled(TerraceChains());
	const int32 TileCells = TerraceTiles ? TerraceTiles->GetTileCells() : TerraceTileCellsInUse(true);
	const TArray<FIntPoint> Painted = CSCityField_PaintedTiles(TerracePages, TileCells);
	const FCSCityField_TerraceReader Reader(TerracePages);
	auto CellAt = [&Reader](int32 X, int32 Y) { return Reader(X, Y); };
	CSCity::FTerraceVectorSettings Unsquared;
	Unsquared.SharpDegrees = 0.0;
	CSCity::FTerraceTileCache AsIs(TileCells);
	AsIs.RecomputeAll(CellAt, Painted, Unsquared);
	AsPainted = CSCity::CountSharpTerraceCornersTiled(AsIs.AllChains());
	// Each one squaring left, and why: worked out once more, telling the log (one tile after another); and the outlines round the first few.
	if (AsBuilt == 0 || CVarCSCityTerraceSquareCorners.GetValueOnAnyThread() == 0) return;
	CSCity::FTerraceVectorSettings Told;
	TArray<FVector2D> Left;
	Told.OnLeftSharp = [this, &Left](const FVector2D& At, double Degrees, const TCHAR* Why)
	{
		UE_LOG(LogCSRoadNet, Display, TEXT("%s: terrace corner left sharp at (%.0f, %.0f), %.1f degrees: %s"), *GetName(), At.X, At.Y, Degrees, Why);
		Left.AddUnique(At);
	};
	CSCity::FTerraceTileCache Telling(TileCells);
	Telling.RecomputeAll(CellAt, Painted, Told);
	const TArray<CSCity::FTerraceChain> Outlines = CSCity::StitchTerraceChains(Telling.AllChains());
	for (int32 I = 0; I < FMath::Min(Left.Num(), 6); I++)
	{
		for (int32 C = 0; C < Outlines.Num(); C++)
		{
			const CSCity::FTerraceChain& Chain = Outlines[C];
			if (!Chain.Points.ContainsByPredicate([&](const FVector2D& P) { return FVector2D::Distance(P, Left[I]) < 120.0; })) continue;
			FString Near;
			for (const FVector2D& P : Chain.Points) if (FVector2D::Distance(P, Left[I]) < 400.0) Near += FString::Printf(TEXT(" (%.1f, %.1f)"), P.X, P.Y);
			UE_LOG(LogCSRoadNet, Display, TEXT("%s:   near (%.0f, %.0f): stretch %d, levels %d|%d, %s, %d points, those within 4 m:%s"), *GetName(), Left[I].X, Left[I].Y, C, Chain.Left, Chain.Right,
				Chain.bClosed ? TEXT("loop") : TEXT("open"), Chain.Points.Num(), *Near);
		}
	}
}

bool ACSCityFieldActor::TerraceWindow(const FBox2D& Box, FIntPoint& OutFirst, FIntPoint& OutSize, TArray<uint32>& OutCells) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_TerraceWindow);
	// CityEditGpu G4: a box's cells still on their way count.
	EnsureCpuCopy();
	if (TerracePages.Num() == 0 || !Box.bIsValid) return false;
	// The cells as the ground has them: the outlines worked out first, and with them where squaring their corners moved cells.
	TerraceChains();
	const FIntPoint First(CSCityField_TerraceCell(Box.Min.X), CSCityField_TerraceCell(Box.Min.Y));
	const FIntPoint Last(CSCityField_TerraceCell(Box.Max.X), CSCityField_TerraceCell(Box.Max.Y));
	bool bAny = false;
	for (int32 Y = CSCityField_TerracePage(0, First.Y).Y; Y <= CSCityField_TerracePage(0, Last.Y).Y && !bAny; Y++) for (int32 X = CSCityField_TerracePage(First.X, 0).X; X <= CSCityField_TerracePage(Last.X, 0).X && !bAny; X++) bAny = TerracePages.Contains(FIntPoint(X, Y));
	if (!bAny) return false;
	OutFirst = First;
	OutSize = Last - First + FIntPoint(1, 1);
	const int32 Count = OutSize.X * OutSize.Y;
	OutCells.SetNumZeroed((Count + 1) / 2);
	bAny = false;
	for (int32 Y = 0; Y < OutSize.Y; Y++)
	{
		for (int32 X = 0; X < OutSize.X; X++)
		{
			const int32 I = Y * OutSize.X + X;
			const int16 Level = TerraceCellAsIs(First.X + X, First.Y + Y);
			bAny |= Level != CSCity::TerraceNone;
			OutCells[I >> 1] |= uint32(uint16(Level)) << ((I & 1) * 16);
		}
	}
	for (int32 PageY = CSCityField_TerracePage(0, First.Y).Y; PageY <= CSCityField_TerracePage(0, Last.Y).Y; PageY++)
	{
		for (int32 PageX = CSCityField_TerracePage(First.X, 0).X; PageX <= CSCityField_TerracePage(Last.X, 0).X; PageX++)
		{
			const TMap<FIntPoint, int16>* Squared = SquaredCells.Find(FIntPoint(PageX, PageY));
			if (!Squared) continue;
			for (const TPair<FIntPoint, int16>& Pair : *Squared)
			{
				const FIntPoint At = Pair.Key - First;
				if (At.X < 0 || At.Y < 0 || At.X >= OutSize.X || At.Y >= OutSize.Y) continue;
				const int32 I = At.Y * OutSize.X + At.X;
				const uint32 Shift = (I & 1) * 16;
				OutCells[I >> 1] = (OutCells[I >> 1] & ~(0xFFFFu << Shift)) | (uint32(uint16(Pair.Value)) << Shift);
				bAny |= Pair.Value != CSCity::TerraceNone;
			}
		}
	}
	// Pages over it with no terrace in it: the same as none, so that painting further off writes nothing here again.
	if (bAny) return true;
	OutCells.Reset();
	OutFirst = FIntPoint::ZeroValue;
	OutSize = FIntPoint::ZeroValue;
	return false;
}

// A terrace outline's edges as the map draws them: white, 10 cm over the top of its higher side.
static void CSCityField_ChainLines(const ACSCityFieldActor& Field, const CSCity::FTerraceChain& Chain, TArray<ACSCityFieldActor::FMapLine>& Out)
{
	const double Z = Field.TerraceTop(FMath::Max(Chain.Left, Chain.Right)) + 10.0;
	const int32 Count = Chain.Points.Num();
	for (int32 I = 0; I + 1 < Count + (Chain.bClosed ? 1 : 0); I++)
	{
		ACSCityFieldActor::FMapLine& Line = Out.AddDefaulted_GetRef();
		Line.A = FVector(Chain.Points[I], Z);
		Line.B = FVector(Chain.Points[(I + 1) % Count], Z);
		Line.Color = FColor(255, 255, 255);
	}
}

TArray<ACSCityFieldActor::FMapLine> ACSCityFieldActor::BuildMapLines() const
{
	TArray<FMapLine> Out;
	if (BrushChannel != ECSCityFieldChannel::Terrace) return Out;
	// CityEditGpu B4 (wave 4 W): made afresh from TerraceChains, in its order, which is what the sets the map keeps a terrace tile at a time
	// (MapOutlineLines) are to come to, line for line.
	for (const CSCity::FTerraceChain& Chain : TerraceChains()) CSCityField_ChainLines(*this, Chain, Out);
	return Out;
}

const TArray<TSharedPtr<const ACSCityFieldActor::FMapLineSet>>& ACSCityFieldActor::MapOutlineLines() const
{
	TerraceChains();
	if (MapOutlineRevision == Vectorizations) return MapOutline;
	// CityEditGpu B4 (wave 4 W): a terrace tile's lines made again only when it came out different (TerraceChains notes those), every tile's when
	// the cache is new or the step another (the lines lie at their levels' tops); then all of them, the tiles row by row.
	if (bMapLinesAll)
	{
		MapOutlineTiles.Reset();
		MapLinesStale.Reset();
		if (TerraceTiles) MapLinesStale.Append(TerraceTiles->Keys());
		bMapLinesAll = false;
	}
	for (const FIntPoint& Key : MapLinesStale)
	{
		const CSCity::FTerraceTile* Tile = TerraceTiles ? TerraceTiles->Find(Key) : nullptr;
		if (!Tile || Tile->Chains.Num() == 0)
		{
			MapOutlineTiles.Remove(Key);
			continue;
		}
		TSharedRef<FMapLineSet> Set = MakeShared<FMapLineSet>();
		for (const CSCity::FTerraceChain& Chain : Tile->Chains) CSCityField_ChainLines(*this, Chain, Set->Lines);
		for (const FMapLine& Line : Set->Lines)
		{
			Set->Box += Line.A;
			Set->Box += Line.B;
		}
		MapOutlineTiles.Add(Key, Set);
	}
	MapLinesStale.Reset();
	TArray<FIntPoint> Keys;
	MapOutlineTiles.GetKeys(Keys);
	Keys.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.Y != B.Y ? A.Y < B.Y : A.X < B.X; });
	MapOutline.Reset(Keys.Num());
	for (const FIntPoint& Key : Keys) MapOutline.Add(MapOutlineTiles[Key]);
	MapOutlineRevision = Vectorizations;
	return MapOutline;
}

void ACSCityFieldActor::MapSets(TArray<TSharedPtr<const FMapTileSet>>& OutTiles, TArray<TSharedPtr<const FMapLineSet>>& OutLines) const
{
	OutTiles.Reset();
	OutLines.Reset();
	if (BrushChannel != ECSCityFieldChannel::Terrace)
	{
		// CityEditGpu G4: the pages a stroke has reached are the preview's (UpdateMapPreview) until what it wrote is back.
		const TSet<FIntPoint>* Skip = MapPreviewPages[int32(MapKind())].Num() > 0 ? &MapPreviewPages[int32(MapKind())] : nullptr;
		TSharedRef<FMapTileSet> All = MakeShared<FMapTileSet>();
		All->Tiles = BuildMap(Skip);
		CSCityField_FinishTiles(*All);
		OutTiles.Add(All);
		return;
	}
	// The terraces: their lines only. The ground's mesh draws their levels (the user, 2026-12-07: a fill at the map's height lay on the
	// ground's tops and fought them for depth); where no network builds ground, the lines are all there is of them.
	// A stroke on: the outlines from before it, off its pages, not worked out again.
	if (bMapStroke)
	{
		OutLines.Append(MapStrokeOld);
		return;
	}
	// CityEditGpu B4 (wave 5 X): the GPU's outlines on their way: the lines drawn last, nothing waiting for them here; the field's ticker draws the
	// map again once they are back (PollOutlines).
	if (OutlinesWaited())
	{
		bMapLinesWaited = true;
		const_cast<ACSCityFieldActor*>(this)->StartFieldTicker();
		OutLines.Append(MapOutline);
		return;
	}
	// CityEditGpu B4 (wave 4 W): a set a terrace tile.
	OutLines.Append(MapOutlineLines());
}

TArray<ACSCityFieldActor::FMapLine> ACSCityFieldActor::MapLinesForTest() const
{
	EnsureCpuCopy();
	// CityEditGpu B4 (wave 5 X): and the outlines on their way from the GPU, waited for: what the map draws once everything has landed.
	TerraceChains();
	TArray<TSharedPtr<const FMapTileSet>> Tiles;
	TArray<TSharedPtr<const FMapLineSet>> Lines;
	MapSets(Tiles, Lines);
	TArray<FMapLine> Out;
	for (const TSharedPtr<const FMapLineSet>& Set : Lines) if (Set) Out.Append(Set->Lines);
	return Out;
}

void ACSCityFieldActor::EndMapStroke()
{
	bMapStroke = false;
	MapStrokeOld.Reset();
	// CityEditGpu G4: the preview goes, drawn empty before the next frame.
	bool bAny = false;
	for (TSet<FIntPoint>& Set : MapPreviewPages)
	{
		bAny |= Set.Num() > 0;
		Set.Reset();
	}
	if (bAny || bMapPreviewDrawn) bMapPreviewDirty = true;
}

CSCity::EPageKind ACSCityFieldActor::MapKind() const
{
	switch (BrushChannel)
	{
	case ECSCityFieldChannel::Terrace: return CSCity::EPageKind::Terrace;
	case ECSCityFieldChannel::PropType: case ECSCityFieldChannel::PropDensity: case ECSCityFieldChannel::PropDirt: return CSCity::EPageKind::Props;
	case ECSCityFieldChannel::BuildingDensity: case ECSCityFieldChannel::BuildingSize: case ECSCityFieldChannel::BuildingStoreys: case ECSCityFieldChannel::BuildingFacing: return CSCity::EPageKind::Building;
	case ECSCityFieldChannel::BuildingBitmap: return CSCity::EPageKind::Bitmap;
	default: return CSCity::EPageKind::Field;
	}
}

bool ACSCityFieldActor::HasMapPreview() const
{
	for (const TSet<FIntPoint>& Set : MapPreviewPages) if (Set.Num() > 0) return true;
	return bMapPreviewDrawn;
}

FBox ACSCityFieldActor::MapPreviewBounds() const
{
	FBox Out(ForceInit);
	const double Z = (Map ? Map->GetComponentLocation() : GetActorLocation()).Z;
	for (const FIntPoint& Key : MapPreviewPages[int32(MapKind())])
	{
		const FVector2D Min = FVector2D(Key) * CSCity::MapPreviewPageCm;
		Out += FVector(Min, Z - CSCityField_MapReach);
		Out += FVector(Min + FVector2D(CSCity::MapPreviewPageCm), Z + CSCityField_MapReach);
	}
	return Out;
}

TArray<FIntPoint> ACSCityFieldActor::MapPreviewPagesForTest() const
{
	return MapPreviewPages[int32(MapKind())].Array();
}

void ACSCityFieldActor::AddMapPreview(CSCity::EPageKind Kind, const TArray<FIntPoint>& Reached)
{
	static_assert(UE_ARRAY_COUNT(MapPreviewPages) == CSCity::NumPageKinds, "a set of preview pages a pool");
	if (Reached.Num() == 0) return;
	// Made now, so that the map's proxy made again below draws them (UCSCityFieldMapComponent::CreateSceneProxy).
	if (!MapPreviewGpu) MapPreviewGpu = MakeShared<CSCity::FMapPreviewGpu>();
	TSet<FIntPoint>& Preview = MapPreviewPages[int32(Kind)];
	const int32 Before = Preview.Num();
	Preview.Append(Reached);
	bMapPreviewDirty = true;
	if (Preview.Num() > Before)
	{
		// The outlines as they were before the stroke, off its pages; the map's own tiles leave them to the preview, and its box takes them in.
		if (Kind == CSCity::EPageKind::Terrace && bMapStroke)
		{
			const TSharedPtr<const FMapLineSet> Off = CSCityField_LinesOff(MapOutline, Preview);
			MapStrokeOld.Reset();
			MapStrokeOld.Add(Off);
		}
		RedrawMap();
	}
	// Drawn before each frame while it changes (UpdateMapPreview).
	if (!MapPreviewHook.IsValid()) MapPreviewHook = FWorldDelegates::OnWorldPreSendAllEndOfFrameUpdates.AddUObject(this, &ACSCityFieldActor::MapPreviewBeforeFrame);
}

void ACSCityFieldActor::MapPreviewBeforeFrame(UWorld* InWorld)
{
	if (InWorld == GetWorld()) UpdateMapPreview();
}

void ACSCityFieldActor::StopMapPreviewHook()
{
	if (MapPreviewHook.IsValid()) FWorldDelegates::OnWorldPreSendAllEndOfFrameUpdates.Remove(MapPreviewHook);
	MapPreviewHook.Reset();
}

void ACSCityFieldActor::MapPreviewPalette(CSCity::EPageKind Kind, CSCity::FMapPreviewDraw& Draw) const
{
	// Each value the shader looks up (CSCityFieldMap.usf's MapSlot) in the colour this map gives a cell of it: a prop layer's tag or tenth;
	// a building map's byte's; a 4 m byte's in the channel the brush paints. Each colour drawn once; none for a clear one. None for the
	// terraces, whose levels the map does not fill (MapSets): their preview is its edges alone (CSCityFieldGpu.h's DrawMapPreview).
	TArray<FColor> ByValue;
	if (Kind == CSCity::EPageKind::Props)
	{
		TArray<uint32> Colors;
		PropMapPalette(Colors, Draw.Layer);
		for (const uint32 Color : Colors) ByValue.Add(FColor(Color));
	}
	else if (Kind == CSCity::EPageKind::Building)
	{
		// CityEditGpu wave 8 L8: a building map's byte's colour, the byte its place in a cell's word.
		TArray<uint32> Colors;
		BuildingMapPalette(Colors, Draw.Layer);
		for (const uint32 Color : Colors) ByValue.Add(FColor(Color));
	}
	else if (Kind == CSCity::EPageKind::Bitmap)
	{
		// CityBitmapLayout step 3: a byte's colour, the bitmap's one layer.
		TArray<uint32> Colors;
		BuildingBitmapPalette(Colors);
		Draw.Layer = 0;
		for (const uint32 Color : Colors) ByValue.Add(FColor(Color));
	}
	else if (Kind == CSCity::EPageKind::Field)
	{
		Draw.Layer = BrushChannel == ECSCityFieldChannel::BuildingStyle ? 1 : BrushChannel == ECSCityFieldChannel::Elevation ? 2 : 0;
		for (int32 Value = 0; Value < 256; Value++) ByValue.Add(CSCityField_Color(BrushChannel, uint8(Value), int8(uint8(Value)), uint8(Value)));
	}
	Draw.Palette.Reset();
	Draw.Slots.Reset(ByValue.Num());
	for (const FColor& Color : ByValue)
	{
		int32 Slot = Color.A > 0 ? Draw.Palette.Find(Color) : INDEX_NONE;
		if (Color.A > 0 && Slot == INDEX_NONE) Slot = Draw.Palette.Add(Color);
		Draw.Slots.Add(Slot == INDEX_NONE ? CSCity::MapNoSlot : uint32(Slot));
	}
}

void ACSCityFieldActor::UpdateMapPreview()
{
	if (!bMapPreviewDirty) return;
	bMapPreviewDirty = false;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_UpdateMapPreview);
	bool bAny = false;
	for (const TSet<FIntPoint>& Set : MapPreviewPages) bAny |= Set.Num() > 0;
	const CSCity::EPageKind Kind = MapKind();
	const TSet<FIntPoint>& Preview = MapPreviewPages[int32(Kind)];
	if (Preview.Num() == 0 && !bMapPreviewDrawn)
	{
		// Nothing drawn and nothing to draw: no more frames until a stroke.
		if (!bAny) StopMapPreviewHook();
		return;
	}
	if (!MapPreviewGpu) MapPreviewGpu = MakeShared<CSCity::FMapPreviewGpu>();
	const TSharedRef<CSCity::FMapPreviewGpu> Gpu = MapPreviewGpu.ToSharedRef();
	const CSCity::FPagePool& Pool = *PoolOf(Kind);
	// Each page's views of the pool as it is now (the stroke's slots where it has them), its neighbours' for the terraces' edges; at the
	// map's height, in its colours.
	CSCity::FMapPreviewDraw Draw;
	Draw.Kind = Kind;
	Draw.FillZ = float((Map ? Map->GetComponentLocation() : GetActorLocation()).Z);
	Draw.Step = TerraceStep;
	Draw.EdgeWidth = CSCityField_MapEdgeWidth;
	const bool bTerrace = Kind == CSCity::EPageKind::Terrace;
	for (const FIntPoint& Key : Preview)
	{
		CSCity::FMapPreviewPage& Page = Draw.Pages.AddDefaulted_GetRef();
		Page.Key = Key;
		Page.Views[0] = Pool.View(Key);
		if (!bTerrace) continue;
		Page.Views[1] = Pool.View(Key - FIntPoint(1, 0));
		Page.Views[2] = Pool.View(Key + FIntPoint(1, 0));
		Page.Views[3] = Pool.View(Key - FIntPoint(0, 1));
		Page.Views[4] = Pool.View(Key + FIntPoint(0, 1));
		Page.bRight = Preview.Contains(Key + FIntPoint(1, 0));
		Page.bUp = Preview.Contains(Key + FIntPoint(0, 1));
	}
	MapPreviewPalette(Kind, Draw);
	// The meshes grow on the render thread, the draw after it using them: nothing here waits for it (CSCityFieldGpu.h). The terraces ask for
	// edges only (no fills: MapSets); a building bitmap page, of 1 m cells, for more fills than a page of 4 m cells.
	const uint32 Count = uint32(Draw.Pages.Num());
	const uint32 FillsPerPage = Kind == CSCity::EPageKind::Bitmap ? CSCity::MapPreviewBitmapQuads : CSCity::MapPreviewFieldQuads;
	CSCity::GrowMapPreview(Gpu, bTerrace ? 0u : Count * FillsPerPage, bTerrace ? Count * CSCity::MapPreviewTerraceQuads : 0u);
	CSCity::DrawMapPreview(Gpu, Pool, Draw);
	bMapPreviewDrawn = Count > 0;
	if (!bAny && !bMapPreviewDrawn) StopMapPreviewHook();
}

void ACSCityFieldActor::SetOverhangInBox(FVector2D Min, FVector2D Max, ECSCityOverhangField Value)
{
	Fill(FBox2D(Min, Max), CSCityField_OverhangMask, uint8(Value));
}

void ACSCityFieldActor::SetCornerStyleInBox(FVector2D Min, FVector2D Max, ECSCityCornerStyle Style)
{
	Fill(FBox2D(Min, Max), CSCityField_CornerMask, uint8(uint8(Style) << 2));
}

void ACSCityFieldActor::SetElevationInBox(FVector2D Min, FVector2D Max, float Metres)
{
	FillHeights(FBox2D(Min, Max), int8(FMath::Clamp(FMath::RoundToInt32(Metres * 100.0f / CSCityField_HeightStep), -127, 127)));
}

void ACSCityFieldActor::SetBuildingStyleInBox(FVector2D Min, FVector2D Max, int32 Style)
{
	FillStyles(FBox2D(Min, Max), uint8(FMath::Clamp(Style, 0, MaxBuildingStyle)));
}

void ACSCityFieldActor::StartPaint()
{
	OnPaintRequest.Broadcast(this);
}

void ACSCityFieldActor::PaintBox()
{
	const FBox2D Box = BrushBox();
	switch (BrushChannel)
	{
	case ECSCityFieldChannel::Overhang: SetOverhangInBox(Box.Min, Box.Max, BrushOverhang); break;
	case ECSCityFieldChannel::CornerStyle: SetCornerStyleInBox(Box.Min, Box.Max, BrushCorner); break;
	case ECSCityFieldChannel::Elevation: SetElevationInBox(Box.Min, Box.Max, BrushElevation); break;
	case ECSCityFieldChannel::BuildingStyle: SetBuildingStyleInBox(Box.Min, Box.Max, BrushStyle); break;
	case ECSCityFieldChannel::PropType: case ECSCityFieldChannel::PropDensity: case ECSCityFieldChannel::PropDirt: PaintPropBox(Box); break;
	case ECSCityFieldChannel::BuildingDensity: SetBuildingDensityInBox(Box.Min, Box.Max, float(BrushBuildingDensity)); break;
	case ECSCityFieldChannel::BuildingSize: SetBuildingSizeInBox(Box.Min, Box.Max, BrushBuildingSize); break;
	case ECSCityFieldChannel::BuildingStoreys: SetBuildingStoreysInBox(Box.Min, Box.Max, BrushBuildingStoreys); break;
	case ECSCityFieldChannel::BuildingFacing: SetBuildingFacingInBox(Box.Min, Box.Max, BrushBuildingFacing); break;
	case ECSCityFieldChannel::BuildingBitmap: SetBuildingBitmapInBox(Box.Min, Box.Max, BrushBuildingBitmap); break;
	case ECSCityFieldChannel::Terrace:
	{
		// The box's top is the ground under the brush actor plus the levels.
		BeginTerraceStroke(GetActorLocation());
		if (StrokeTerrace == CSCity::TerraceNone) ClearTerraceInBox(Box.Min, Box.Max);
		else SetTerraceInBox(Box.Min, Box.Max, float(TerraceTop(StrokeTerrace)));
		bStrokeTerrace = false;
		break;
	}
	}
}

void ACSCityFieldActor::EraseBox()
{
	const FBox2D Box = BrushBox();
	// CityEditGpu A4: every layer off, then whatever stands there told once, round all they changed; the props on their own path
	// (PropsChanged), as ever; the building bitmap tells nothing (nothing reads it yet).
	bHoldChanged = true;
	HeldBox = FBox2D(ForceInit);
	Fill(Box, 0xFF, 0);
	FillHeights(Box, 0);
	FillStyles(Box, 0);
	EraseBuildingBox(Box);
	EraseBuildingBitmapBox(Box);
	ErasePropBox(Box);
	ClearTerraceInBox(Box.Min, Box.Max);
	bHoldChanged = false;
	if (HeldBox.bIsValid) Changed(HeldBox);
}

void ACSCityFieldActor::ClearField()
{
	Modify();
	// What is on its way lands first, so that nothing lands over the cleared field.
	EnsureCpuCopy();
	const FBox2D Box = PaintedBox();
	Pages.Reset();
	NumPages = 0;
	TerracePages.Reset();
	NumTerracePages = 0;
	TerracePagesReplaced();
	ClearBuildingMaps();
	ClearBuildingBitmap();
	ClearProps();
	TerraceRevision++;
	if (Box.bIsValid) Changed(Box);
	else RedrawMap();
}

void ACSCityFieldActor::PaintDab(FVector2D World)
{
	if (PaintPropDab(World)) return;
	// CityEditGpu wave 8 L8: the building maps (CSCityFieldBuildingMaps.cpp); CityBitmapLayout step 3: the building bitmap
	// (CSCityFieldBuildingBitmap.cpp).
	if (PaintBuildingDab(World)) return;
	if (PaintBuildingBitmapDab(World)) return;
	const double Radius = FMath::Max(double(BrushRadius), 0.5) * 100.0;
	const FBox2D Box(World - FVector2D(Radius), World + FVector2D(Radius));
	// CityEditGpu G1, G4: one pass over the pages the dab reaches, on the GPU (CSCityFieldBrush.usf), by the rule the CPU's loop had: a cell
	// whose middle is within the radius takes the value. The map shows it from the pages (UpdateMapPreview); the CPU's copy follows when the
	// stroke has ended and what it wrote has come back (LandReadbacks).
	CSCity::FPageDab Dab;
	Dab.Centre = World;
	Dab.Radius = Radius;
	TArray<FIntPoint> Reached;
	bool bWrote = false;
	CSCity::EPageKind Kind = CSCity::EPageKind::Field;
	if (BrushChannel == ECSCityFieldChannel::Terrace)
	{
		if (!bStrokeTerrace) BeginTerraceStroke(FVector(World, GetActorLocation().Z));
		BeginGpuStroke(CSCity::EPageKind::Terrace);
		Dab.Mask = 0xFFFFu;
		Dab.Value = uint32(uint16(StrokeTerrace));
		bWrote = TerraceResident().Dab(Dab, &Reached);
		// CityEditGpu B4 (wave 4 W): the tiles of the cells it may have written, worked out again once they are back.
		if (bWrote) TerraceCellsWritten(FIntPoint(CSCityField_TerraceCell(Box.Min.X), CSCityField_TerraceCell(Box.Min.Y)), FIntPoint(CSCityField_TerraceCell(Box.Max.X), CSCityField_TerraceCell(Box.Max.Y)));
		Kind = CSCity::EPageKind::Terrace;
		// CityEditGpu A2: the map shows the stroke without working the outlines out again; its end does, once. Until it reaches a page, the
		// outlines as they were before it.
		if (!bMapStroke)
		{
			bMapStroke = true;
			MapStrokeOld = MapOutline;
		}
	}
	else
	{
		switch (BrushChannel)
		{
		case ECSCityFieldChannel::Overhang: Dab.Mask = CSCityField_OverhangMask; Dab.Value = uint8(BrushOverhang); break;
		case ECSCityFieldChannel::CornerStyle: Dab.Mask = CSCityField_CornerMask; Dab.Value = uint8(uint8(BrushCorner) << 2); break;
		// The heights and the building styles are layers of their own, a byte a cell (CSCityFieldGpu.h).
		case ECSCityFieldChannel::Elevation: Dab.Layer = 2; Dab.Mask = 0xFFu; Dab.Value = uint8(int8(FMath::Clamp(FMath::RoundToInt32(BrushElevation * 100.0f / CSCityField_HeightStep), -127, 127))); break;
		case ECSCityFieldChannel::BuildingStyle: Dab.Layer = 1; Dab.Mask = 0xFFu; Dab.Value = uint8(FMath::Clamp(BrushStyle, 0, MaxBuildingStyle)); break;
		// The terraces above; the prop layers, the building maps and the building bitmap are painted by their own dabs (PaintPropDab,
		// PaintBuildingDab, PaintBuildingBitmapDab).
		case ECSCityFieldChannel::Terrace: case ECSCityFieldChannel::PropType: case ECSCityFieldChannel::PropDensity: case ECSCityFieldChannel::PropDirt: return;
		case ECSCityFieldChannel::BuildingDensity: case ECSCityFieldChannel::BuildingSize: case ECSCityFieldChannel::BuildingStoreys: case ECSCityFieldChannel::BuildingFacing: return;
		case ECSCityFieldChannel::BuildingBitmap: return;
		}
		BeginGpuStroke(CSCity::EPageKind::Field);
		bWrote = FieldResident().Pool.Dab(Dab, nullptr, &Reached);
	}
	bStrokeOn = true;
	StrokeBox += Box;
	if (!bWrote) return;
	bStrokeWrote = true;
	// Only the map: the buildings wait for the stroke's end.
	AddMapPreview(Kind, Reached);
}

void ACSCityFieldActor::EndPaintStroke()
{
	bStrokeTerrace = false;
	// CityEditGpu G1, G4: what the stroke wrote on the GPU makes the pages (every copy made from now on reads them), and is read back, once; the
	// CPU's copy follows when it is back, and the stroke is finished then (FinishStroke: the map's preview goes, emptied pages go). The
	// transaction it ends in counts it as a change before then (StrokeSerial).
	EndGpuStrokes();
	if (bStrokeWrote) StrokeSerial++;
	bStrokeWrote = false;
	if (bStrokeOn)
	{
		bStrokeOn = false;
		bStrokeEnding = true;
		if (Readbacks.Num() == 0) FinishStroke();
	}
	// CityEditGpu B4 (wave 5 X): the outlines of what it wrote worked out on the GPU now, from its pages there: they come back with its cells
	// (before anything below is told of it, so that a reader there finds them on their way).
	KickOutlines();
	// The prop layers tell the road networks of their box; what reads them there reads the GPU's copy, or the CPU's caught up first.
	EndPropStroke();
	if (!StrokeBox.bIsValid) return;
	const FBox2D Box = StrokeBox;
	StrokeBox = FBox2D(ForceInit);
	Changed(Box);
}

void ACSCityFieldActor::BeginGpuStroke(CSCity::EPageKind Kind)
{
	// What changed on the CPU since the last copy goes up first: the stroke builds on the pages as the CPU has them there. Only then does it
	// wait for what is on its way back (an edit on the CPU landed it already; a load or an undo put back the pages it would land on).
	switch (Kind)
	{
	case CSCity::EPageKind::Terrace:
	{
		CSCity::FTerraceResident& Resident = TerraceResident();
		if (Resident.Pool.IsStroke()) return;
		if (Resident.HasCpuChanges()) EnsureCpuCopy();
		Resident.Sync(TerracePages);
		return;
	}
	case CSCity::EPageKind::Props:
	{
		CSCity::FPropResident& Resident = PropResident();
		if (Resident.Pool.IsStroke()) return;
		if (Resident.HasCpuChanges()) EnsureCpuCopy();
		Resident.Sync(PropPages);
		return;
	}
	case CSCity::EPageKind::Building:
	{
		CSCity::FBuildingMapsResident& Resident = BuildingResident();
		if (Resident.Pool.IsStroke()) return;
		if (Resident.HasCpuChanges()) EnsureCpuCopy();
		Resident.Sync(BuildingPages);
		return;
	}
	case CSCity::EPageKind::Bitmap:
	{
		CSCity::FBuildingBitmapResident& Resident = BitmapResident();
		if (Resident.Pool.IsStroke()) return;
		if (Resident.HasCpuChanges()) EnsureCpuCopy();
		Resident.Sync(BitmapPages);
		return;
	}
	default:
	{
		CSCity::FFieldResident& Resident = FieldResident();
		if (Resident.Pool.IsStroke()) return;
		if (Resident.HasCpuChanges()) EnsureCpuCopy();
		Resident.Sync(Pages);
		return;
	}
	}
}

void ACSCityFieldActor::EndGpuStrokes(bool bReadBack)
{
	// Each pool's stroke: what it wrote since it was last read back (by a reader in its middle), read back once, and its slots its pages'.
	auto End = [this, bReadBack](CSCity::FPagePool& Pool, CSCity::EPageKind Kind)
	{
		if (bReadBack && !Pool.IsStrokeRead())
		{
			if (const TSharedPtr<CSCity::FPageReadback> Readback = Pool.ReadStroke(Kind)) QueueReadback(Readback.ToSharedRef());
		}
		return Pool.EndStroke();
	};
	if (TerraceGpu && TerraceGpu->Pool.IsStroke()) TerraceGpu->Restroked(End(TerraceGpu->Pool, CSCity::EPageKind::Terrace));
	if (FieldGpu && FieldGpu->Pool.IsStroke())
	{
		End(FieldGpu->Pool, CSCity::EPageKind::Field);
		FieldGpu->Republish();
	}
	if (PropGpu && PropGpu->Pool.IsStroke())
	{
		End(PropGpu->Pool, CSCity::EPageKind::Props);
		PropGpu->Republish();
	}
	if (BuildingGpu && BuildingGpu->Pool.IsStroke())
	{
		End(BuildingGpu->Pool, CSCity::EPageKind::Building);
		BuildingGpu->Republish();
	}
	if (BitmapGpu && BitmapGpu->Pool.IsStroke()) End(BitmapGpu->Pool, CSCity::EPageKind::Bitmap);
}

void ACSCityFieldActor::PeekGpuStrokes()
{
	// CityEditGpu G4: a reader in the middle of a stroke: what each stroke on has written since it was last read back, read back now.
	auto Peek = [this](CSCity::FPagePool& Pool, CSCity::EPageKind Kind)
	{
		if (!Pool.IsStroke() || Pool.IsStrokeRead()) return;
		if (const TSharedPtr<CSCity::FPageReadback> Readback = Pool.ReadStroke(Kind)) QueueReadback(Readback.ToSharedRef());
	};
	if (TerraceGpu) Peek(TerraceGpu->Pool, CSCity::EPageKind::Terrace);
	if (FieldGpu) Peek(FieldGpu->Pool, CSCity::EPageKind::Field);
	if (PropGpu) Peek(PropGpu->Pool, CSCity::EPageKind::Props);
	if (BuildingGpu) Peek(BuildingGpu->Pool, CSCity::EPageKind::Building);
	if (BitmapGpu) Peek(BitmapGpu->Pool, CSCity::EPageKind::Bitmap);
}

void ACSCityFieldActor::DropGpuStroke()
{
	EndGpuStrokes(/*bReadBack*/ false);
	Readbacks.Reset();
	// CityEditGpu B4 (wave 5 X): the outlines of the cells undone let go of (they land to nothing).
	OutlineRun.Reset();
	bStrokeOn = false;
	bStrokeEnding = false;
	bStrokeWrote = false;
	PropStrokeBox = FBox2D(ForceInit);
	EndMapStroke();
}

void ACSCityFieldActor::QueueReadback(const TSharedRef<CSCity::FPageReadback>& Readback)
{
	Readbacks.Add(Readback);
	StartFieldTicker();
}

bool ACSCityFieldActor::PollReadbacks()
{
	LandReadbacks(/*bWait*/ false);
	// CityEditGpu B4 (wave 5 X): and the GPU's outlines: started when wanted, the map drawn again once they are back; ticking on meanwhile.
	PollOutlines();
	// CityLotEdit: the manual buildings moved, once back; their facades' hand-overs between a hot page and a cold one.
	if (ManualGpu) ManualGpu->LandReadbacks(/*bWait*/ false);
	if (ManualFacades) ManualFacades->Tick();
	const bool bManualBusy = (ManualGpu && ManualGpu->IsReadbackPending()) || (ManualFacades && ManualFacades->IsBusy());
	// CityEditGpu wave 7 T7: and while a road's cut is still to be worked out, or what it changed to be told.
	if (Readbacks.Num() > 0 || OutlineRunPending() || bMapLinesWaited || bCutStale || CutChangedBox.bIsValid || bManualBusy) return true;
	ReadbackTicker.Reset();
	return false;
}

void ACSCityFieldActor::EnsureCpuCopy() const
{
	if (!IsInGameThread() || bLanding) return;
	// const_cast: what lands is what the GPU already has, after which the field reads as it would had it been read back at once. CityEditGpu
	// G4: in the middle of a stroke, what it has written so far is read back first (at most once a dab that wrote).
	ACSCityFieldActor* Self = const_cast<ACSCityFieldActor*>(this);
	if (bStrokeOn) Self->PeekGpuStrokes();
	if (Readbacks.Num() > 0)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_EnsureCpuCopy);
		Self->LandReadbacks(/*bWait*/ true);
	}
	// CityEditGpu B4 (wave 5 X): and the outlines the GPU is working out of the cells as they are, the rest of what is on its way back
	// (IsReadbackPending): waited for in the same wait (the GPU is idle by now), so that a reader after this finds everything landed.
	if (OutlineRunPending() && OutlineRun->Run) OutlineRun->Run->Wait();
}

void ACSCityFieldActor::LandReadbacks(bool bWait)
{
	if (bLanding || Readbacks.Num() == 0) return;
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_LandReadbacks);
	TGuardValue<bool> Landing(bLanding, true);
	// The render thread looks at those not back yet, in order, up to the first still on its way; waiting, it lets the GPU go idle first.
	TArray<TSharedRef<CSCity::FPageReadback>> Waiting;
	for (const TSharedRef<CSCity::FPageReadback>& One : Readbacks) if (One->State.load(std::memory_order_acquire) == 0) Waiting.Add(One);
	if (Waiting.Num() > 0)
	{
		ENQUEUE_RENDER_COMMAND(CSCityFieldReadbacks)([Waiting, bWait](FRHICommandListImmediate& RHICmdList)
		{
			if (bWait) RHICmdList.SubmitAndBlockUntilGPUIdle();
			for (const TSharedRef<CSCity::FPageReadback>& One : Waiting) if (!One->Look(bWait)) break;
		});
		// Without waiting, what it finds lands on a later tick.
		if (bWait) FlushRenderingCommands();
	}
	int32 Landed = 0;
	while (Landed < Readbacks.Num() && Readbacks[Landed]->State.load(std::memory_order_acquire) != 0) LandReadback(*Readbacks[Landed++]);
	if (Landed == 0) return;
	Readbacks.RemoveAt(0, Landed);
	RedrawMap();
	// The last of an ended stroke (or box): it is done.
	if (Readbacks.Num() == 0 && bStrokeEnding && !bStrokeOn) FinishStroke();
}

void ACSCityFieldActor::LandReadback(const CSCity::FPageReadback& Readback)
{
	if (Readback.State.load(std::memory_order_acquire) != 1)
	{
		UE_LOG(LogCSRoadNet, Error, TEXT("%s: %d pages a stroke or a box wrote did not come back from the GPU; the CPU's copy of them is behind until they are written again"), *GetName(), Readback.Pages.Num());
		return;
	}
	// Written as they are, not told to the copy on the GPU: they are its.
	if (Readback.Kind == CSCity::EPageKind::Props)
	{
		LandPropReadback(Readback);
		return;
	}
	if (Readback.Kind == CSCity::EPageKind::Building)
	{
		LandBuildingReadback(Readback);
		return;
	}
	if (Readback.Kind == CSCity::EPageKind::Bitmap)
	{
		LandBitmapReadback(Readback);
		return;
	}
	const bool bTerrace = Readback.Kind == CSCity::EPageKind::Terrace;
	const int32 Words = Readback.Words;
	for (int32 I = 0; I < Readback.Pages.Num(); I++)
	{
		const FIntPoint Key = Readback.Pages[I];
		const uint32* From = Readback.Data.GetData() + int64(I) * Readback.Layers * Words;
		if (bTerrace)
		{
			FCSCityTerracePage& Page = TerracePages.FindOrAdd(Key);
			Page.Cells.SetNumUninitialized(CSCityField_TerracePageBytes);
			for (int32 W = 0; W < Words; W++)
			{
				Page.Cells[2 * W] = int16(uint16(From[W] & 0xFFFFu));
				Page.Cells[2 * W + 1] = int16(uint16(From[W] >> 16));
			}
			continue;
		}
		// The 4 m field's three layers, four cells to a word: the cells, the building styles, the heights; a page holds the last two only
		// where it did or they are not all 0.
		FCSCityFieldPage& Page = Pages.FindOrAdd(Key);
		auto ByteAt = [From, Words](int32 Layer, int32 Cell) { return uint8((From[Layer * Words + (Cell >> 2)] >> ((Cell & 3) * 8)) & 0xFFu); };
		auto AnyIn = [From, Words](int32 Layer)
		{
			for (int32 W = 0; W < Words; W++) if (From[Layer * Words + W] != 0u) return true;
			return false;
		};
		Page.Cells.SetNumUninitialized(CSCityField_PageBytes);
		for (int32 Cell = 0; Cell < CSCityField_PageBytes; Cell++) Page.Cells[Cell] = ByteAt(0, Cell);
		if (Page.Styles.Num() > 0 || AnyIn(1))
		{
			Page.Styles.SetNumUninitialized(CSCityField_PageBytes);
			for (int32 Cell = 0; Cell < CSCityField_PageBytes; Cell++) Page.Styles[Cell] = ByteAt(1, Cell);
		}
		if (Page.Heights.Num() > 0 || AnyIn(2))
		{
			Page.Heights.SetNumUninitialized(CSCityField_PageBytes);
			for (int32 Cell = 0; Cell < CSCityField_PageBytes; Cell++) Page.Heights[Cell] = int8(ByteAt(2, Cell));
		}
	}
	if (!bTerrace)
	{
		NumPages = Pages.Num();
		return;
	}
	TerraceRevision++;
	NumTerracePages = TerracePages.Num();
}

void ACSCityFieldActor::FinishStroke()
{
	bStrokeEnding = false;
	// The map's preview goes: drawn again with the outlines worked out again; the pages and the prop layers it emptied go.
	EndMapStroke();
	DropEmptyPages();
	DropEmptyPropPages();
	DropEmptyBuildingPages();
	DropEmptyBitmapPages();
	RedrawMap();
}

void ACSCityFieldActor::StopReadbacks()
{
	if (ReadbackTicker.IsValid()) FTSTicker::RemoveTicker(ReadbackTicker);
	ReadbackTicker.Reset();
}

uint8 ACSCityFieldActor::FieldByteForTest(int32 CellX, int32 CellY, int32 Layer) const
{
	const FCSCityFieldPage* Page = Pages.Find(CSCityField_Page(CellX, CellY));
	if (!Page) return 0;
	const int32 Index = CSCityField_Index(CellX, CellY);
	if (Layer == 0) return Page->Cells.IsValidIndex(Index) ? Page->Cells[Index] : uint8(0);
	if (Layer == 1) return Page->Styles.IsValidIndex(Index) ? Page->Styles[Index] : uint8(0);
	return Page->Heights.IsValidIndex(Index) ? uint8(Page->Heights[Index]) : uint8(0);
}

int32 ACSCityFieldActor::GpuBytes() const
{
	EnsureCpuCopy();
	// CityEditGpu wave 8 L8: the building maps' pool too, a word a cell (CSCityFieldBuildingMaps.h); CityBitmapLayout step 3: and the building
	// bitmap's, a byte a cell (CSCityFieldBuildingBitmap.h).
	const int64 Bitmap = BitmapGpu ? int64(BitmapGpu->Pool.Capacity) * CSCity::BitmapPageBytes : 0;
	const int64 Buildings = (BuildingGpu ? int64(BuildingGpu->Pool.Capacity) * CSCity::BuildingPageWords * int64(sizeof(uint32)) : 0) + Bitmap;
	if (Pages.Num() == 0) return int32(FMath::Min<int64>(Buildings, MAX_int32));
	FIntPoint Min(MAX_int32, MAX_int32);
	FIntPoint Max(MIN_int32, MIN_int32);
	for (const TPair<FIntPoint, FCSCityFieldPage>& Pair : Pages)
	{
		Min = Min.ComponentMin(Pair.Key);
		Max = Max.ComponentMax(Pair.Key);
	}
	// CityEditGpu G1: the page table, and the pool's slots of its three layers (CSCityFieldGpu.h; the heights go up too, for the brush).
	const CSCity::FFieldResident& Resident = FieldResident();
	const int64 Pool = int64(Resident.Pool.Capacity) * Resident.Pool.Config.Layers * CSCityField_PageBytes;
	return int32(FMath::Min<int64>(int64(Max.X - Min.X + 1) * (Max.Y - Min.Y + 1) * int64(sizeof(uint32)) + Pool + Buildings, MAX_int32));
}

int32 ACSCityFieldActor::MapTiles() const
{
	EnsureCpuCopy();
	return BuildMap().Num();
}

TArray<ACSCityFieldActor::FMapTile> ACSCityFieldActor::BuildMap(const TSet<FIntPoint>* Skip) const
{
	TArray<FMapTile> Out;
	if (BuildPropMap(Out, Skip)) return Out;
	if (BuildBuildingMap(Out, Skip)) return Out;
	if (BuildBuildingBitmapMap(Out, Skip)) return Out;
	// The terraces have no tiles: the ground draws their levels, the map their lines (MapSets).
	if (BrushChannel == ECSCityFieldChannel::Terrace) return Out;
	for (const TPair<FIntPoint, FCSCityFieldPage>& Pair : Pages)
	{
		// CityEditGpu G4: a page the map's preview draws.
		if (Skip && Skip->Contains(Pair.Key)) continue;
		const FCSCityFieldPage& Page = Pair.Value;
		const FVector2D Origin(Pair.Key.X * CSCityField_PageCm, Pair.Key.Y * CSCityField_PageCm);
		for (int32 Y = 0; Y < CSCityField_PageCells; Y++)
		{
			// Each row's cells of one colour, as one tile.
			for (int32 X = 0; X < CSCityField_PageCells;)
			{
				const int32 Index = Y * CSCityField_PageCells + X;
				auto ColorAt = [&Page, this](int32 Cell) { return CSCityField_Color(BrushChannel, Page.Cells[Cell], Page.Heights.Num() > 0 ? Page.Heights[Cell] : int8(0), Page.Styles.Num() > 0 ? Page.Styles[Cell] : uint8(0)); };
				const FColor Color = ColorAt(Index);
				int32 End = X + 1;
				while (End < CSCityField_PageCells && ColorAt(Y * CSCityField_PageCells + End) == Color) End++;
				if (Color.A > 0)
				{
					FMapTile& Tile = Out.AddDefaulted_GetRef();
					Tile.Box = FBox2D(Origin + FVector2D(X, Y) * CSCityField_CellCm, Origin + FVector2D(End, Y + 1) * CSCityField_CellCm);
					Tile.Color = Color;
				}
				X = End;
			}
		}
	}
	return Out;
}

FBox2D ACSCityFieldActor::BrushBox() const
{
	const FBox Box = Brush->CalcBounds(Brush->GetComponentTransform()).GetBox();
	return FBox2D(FVector2D(Box.Min), FVector2D(Box.Max));
}

uint8 ACSCityFieldActor::ValueAt(const FVector2D& World) const
{
	EnsureCpuCopy();
	const int32 X = CSCityField_Cell(World.X);
	const int32 Y = CSCityField_Cell(World.Y);
	const FCSCityFieldPage* Page = Pages.Find(CSCityField_Page(X, Y));
	return Page ? Page->Cells[CSCityField_Index(X, Y)] : 0;
}

ECSCityOverhangField ACSCityFieldActor::OverhangAt(FVector2D World) const
{
	return ECSCityOverhangField(ValueAt(World) & CSCityField_OverhangMask);
}

ECSCityCornerStyle ACSCityFieldActor::CornerStyleAt(FVector2D World) const
{
	return ECSCityCornerStyle((ValueAt(World) & CSCityField_CornerMask) >> 2);
}

float ACSCityFieldActor::ElevationAt(FVector2D World) const
{
	EnsureCpuCopy();
	const int32 X = CSCityField_Cell(World.X);
	const int32 Y = CSCityField_Cell(World.Y);
	const FCSCityFieldPage* Page = Pages.Find(CSCityField_Page(X, Y));
	return Page && Page->Heights.Num() > 0 ? float(Page->Heights[CSCityField_Index(X, Y)]) * float(CSCityField_HeightStep) * 0.01f : 0.0f;
}

int32 ACSCityFieldActor::BuildingStyleAt(FVector2D World) const
{
	EnsureCpuCopy();
	const int32 X = CSCityField_Cell(World.X);
	const int32 Y = CSCityField_Cell(World.Y);
	const FCSCityFieldPage* Page = Pages.Find(CSCityField_Page(X, Y));
	return Page && Page->Styles.Num() > 0 ? int32(Page->Styles[CSCityField_Index(X, Y)]) : 0;
}

double ACSCityFieldActor::MaxElevation() const
{
	EnsureCpuCopy();
	int32 Most = 0;
	for (const TPair<FIntPoint, FCSCityFieldPage>& Pair : Pages) for (const int8 Height : Pair.Value.Heights) Most = FMath::Max(Most, FMath::Abs(int32(Height)));
	return Most * CSCityField_HeightStep;
}

FBox2D ACSCityFieldActor::PaintedBox() const
{
	EnsureCpuCopy();
	FBox2D Box(ForceInit);
	for (const TPair<FIntPoint, FCSCityFieldPage>& Pair : Pages)
	{
		const FVector2D Min(Pair.Key.X * CSCityField_PageCm, Pair.Key.Y * CSCityField_PageCm);
		Box += Min;
		Box += Min + FVector2D(CSCityField_PageCm);
	}
	for (const TPair<FIntPoint, FCSCityTerracePage>& Pair : TerracePages)
	{
		const FVector2D Min(Pair.Key.X * CSCityField_TerracePageCm, Pair.Key.Y * CSCityField_TerracePageCm);
		Box += Min;
		Box += Min + FVector2D(CSCityField_TerracePageCm);
	}
	Box += PropPagesBox();
	Box += BuildingPagesBox();
	return Box;
}

TSharedPtr<CSCity::FFacadeFieldGpu> ACSCityFieldActor::GpuField() const
{
	// CityEditGpu G1: a pool of pages on the GPU (CSCityFieldGpu.h), each written again only when it changed on the CPU (the brush writes it
	// there itself); while a stroke is on, the copy from before it as it was.
	CSCity::FFieldResident& Resident = FieldResident();
	if (!Resident.Pool.IsStroke()) EnsureCpuCopy();
	return Resident.Update(Pages);
}

void ACSCityFieldActor::RedrawMap()
{
	if (!Map) return;
	Map->MarkRenderStateDirty();
	Map->UpdateBounds();
}

void ACSCityFieldActor::Changed(const FBox2D& Box)
{
	// CityEditGpu A4: an edit of several layers (EraseBox) tells of them once, when it is done.
	if (bHoldChanged)
	{
		HeldBox += Box;
		return;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCityField_Changed);
	Revision++;
	RedrawMap();
	// Whatever may look at those cells: a building's corners read the cells round them, so a cell further on all round.
	GroundChanged(GetWorld(), Box.ExpandBy(CSCityField_CellCm));
}

void ACSCityFieldActor::GroundChanged(UWorld* World, const FBox2D& Box)
{
	if (!World) return;
	for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(World)) Network->FieldChanged(Box);
	for (ACSCityStreetActor* Street : TActorRange<ACSCityStreetActor>(World)) if (!ACSRoadNetworkActor::NetworkOf(Street)) Street->FieldChanged(Box);
	for (ACSCityBuildingActor* Building : TActorRange<ACSCityBuildingActor>(World)) Building->FieldChanged(Box);
	// CityLotEdit: and the field's manual buildings over it, scanned as the buildings placed by hand are.
	for (ACSCityFieldActor* Field : TActorRange<ACSCityFieldActor>(World)) if (IsValid(Field)) Field->ManualGroundChanged(Box);
}

void ACSCityFieldActor::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents();
	// CityEditGpu G1: a stroke's pages still on their way land first: the pages below are all of them.
	EnsureCpuCopy();
	NumPages = Pages.Num();
	NumTerracePages = TerracePages.Num();
	TerraceRevision++;
	// CityEditGpu A1, A2: the pages may not be those the copy on the GPU and the map were made of.
	TerracePagesReplaced();
	PropsReloaded();
	// CityEditGpu wave 8 L8: and the building maps'; CityBitmapLayout step 3: and the building bitmap's (nothing reads it: not in the box below).
	BuildingPagesReloaded();
	BitmapPagesReloaded();
	// CityLotEdit: the manual buildings' table on the GPU and their facades, made the first time (registered again, they stand as they are).
	NumManualLots = ManualLots.Num();
	const bool bManualNew = !ManualGpu;
	EnsureManual();
	FBox2D ManualBox(ForceInit);
	if (bManualNew) for (const FCSCityManualLot& Lot : ManualLots) ManualBox += Lot.ReservedBox();
	// What loaded before this did not see it.
	if (!IsTemplate() && (Pages.Num() > 0 || TerracePages.Num() > 0 || BuildingPages.Num() > 0)) Changed(PaintedBox());
	if (!IsTemplate() && ManualBox.bIsValid) ManualLotsChanged(ManualBox);
	// CityEditGpu G4: in an editor, the compute pipelines a stroke uses made in the background (once a process), and the material the map's
	// preview draws its edges in (Scripts/CS2Road/MakeCityFieldMapMaterial.py; the tiles' without it).
	UWorld* InWorld = GetWorld();
	if (IsTemplate() || !InWorld || InWorld->IsGameWorld() || IsRunningCommandlet()) return;
	CSCity::WarmFieldPipelines();
	if (!MapEdgeMaterial) MapEdgeMaterial = LoadObject<UMaterialInterface>(nullptr, CSCityField_MapMaterial, nullptr, LOAD_NoWarn | LOAD_Quiet);
}

void ACSCityFieldActor::Destroyed()
{
	// The pages still on their way land first (PaintedBox), and nothing lands after.
	const FBox2D Box = PaintedBox();
	StopReadbacks();
	StopMapPreviewHook();
	// CityLotEdit: the manual buildings go with it; the batch plots under them come back.
	FBox2D ManualBox(ForceInit);
	for (const FCSCityManualLot& Lot : GetManualLots()) ManualBox += Lot.ReservedBox();
	if (ManualFacades) ManualFacades->ReleaseAll();
	ManualFacades.Reset();
	ManualGpu.Reset();
	Super::Destroyed();
	if (Box.bIsValid) Changed(Box);
	if (ManualBox.bIsValid) GroundChanged(GetWorld(), ManualBox.ExpandBy(CellCm));
}

bool ACSCityFieldActor::Modify(bool bAlwaysMarkDirty)
{
	// CityEditGpu G1, G4: a transaction's "before" is what the GPU has: the CPU's copy caught up the first time the field goes into one.
	// Outside one nothing keeps it, and the edits write the GPU's pages (the few still on the CPU catch the copy up themselves). In the middle
	// of a stroke, the stroke is split there (EndGpuStrokes): its next dab starts again from its pages and what the edit wrote. (The map's
	// preview makes no component on the field any more, whose AddOwnedComponent called this in the middle of a stroke: CityEditGpu G4, 11-19.)
	if (bStrokeOn) EndGpuStrokes();
	// CityLotEdit: and the manual buildings moved, which only these wait for (Find never does: their readers on the CPU land them themselves).
	if (GUndo && !GUndo->ContainsObject(this))
	{
		EnsureCpuCopy();
		if (ManualGpu) ManualGpu->LandReadbacks(/*bWait*/ ManualGpu->IsReadbackPending());
	}
	return Super::Modify(bAlwaysMarkDirty);
}

void ACSCityFieldActor::PreSave(FObjectPreSaveContext ObjectSaveContext)
{
	// CityEditGpu G1: the pages saved are the GPU's (CityLotEdit: the manual buildings too).
	EnsureCpuCopy();
	if (ManualGpu) ManualGpu->LandReadbacks(/*bWait*/ ManualGpu->IsReadbackPending());
	Super::PreSave(ObjectSaveContext);
}

void ACSCityFieldActor::PreDuplicate(FObjectDuplicationParameters& DupParams)
{
	EnsureCpuCopy();
	if (ManualGpu) ManualGpu->LandReadbacks(/*bWait*/ ManualGpu->IsReadbackPending());
	Super::PreDuplicate(DupParams);
}

void ACSCityFieldActor::BeginDestroy()
{
	StopReadbacks();
	Readbacks.Reset();
	OutlineRun.Reset();
	StopMapPreviewHook();
	ManualFacades.Reset();
	ManualGpu.Reset();
	Super::BeginDestroy();
}

#if WITH_EDITOR
void ACSCityFieldActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	// CityEditGpu G4: the preview shows the channel the brush paints, the terraces' edges at their steps.
	bMapPreviewDirty = true;
	// Every terrace's top is a number of steps: a step of another size moves them all.
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ACSCityFieldActor, TerraceStep) && HasTerraces())
	{
		TerraceRevision++;
		// CityEditGpu B4 (wave 4 W): no outline changes, every top does: the log cannot say which tiles changed, and the map's lines move.
		bTerraceLogAll = true;
		// CityEditGpu wave 7 T7: and where a road stands off a top (half a step) may change: the cut worked out again.
		if (TerraceRoadWork() != 0u)
		{
			TerraceWrites++;
			bCutStale = true;
		}
		Changed(PaintedBox());
		return;
	}
	// The map shows the channel the brush paints.
	RedrawMap();
}

void ACSCityFieldActor::PreEditUndo()
{
	// CityEditGpu G1: what is on its way lands first, so that what redo puts back (the field as it is now, saved after this) has it.
	EnsureCpuCopy();
	if (ManualGpu) ManualGpu->LandReadbacks(/*bWait*/ ManualGpu->IsReadbackPending());
	Super::PreEditUndo();
}

void ACSCityFieldActor::PostEditUndo()
{
	Super::PostEditUndo();
	// CityEditGpu G1: the pages are what the undo put back: a stroke on the GPU is over (they are all written again from them below).
	DropGpuStroke();
	NumPages = Pages.Num();
	NumTerracePages = TerracePages.Num();
	TerraceRevision++;
	TerracePagesReplaced();
	PropsReloaded();
	// CityEditGpu wave 8 L8: and the building maps' (what the plots read of them changed with the undo: the box below reaches them all);
	// CityBitmapLayout step 3: and the building bitmap's.
	BuildingPagesReloaded();
	BitmapPagesReloaded();
	// CityLotEdit: the manual buildings' table on the GPU and their facades, from the CPU's copy the undo put back (the box below reaches them).
	ManualLotsReloaded();
	const FBox2D Box = PaintedBox();
	// Whatever the undo took away is somewhere the buildings were written from: let them all look.
	Changed(Box.bIsValid ? Box.ExpandBy(1e7) : FBox2D(FVector2D(-1e7), FVector2D(1e7)));
}
#endif
