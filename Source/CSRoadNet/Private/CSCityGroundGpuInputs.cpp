#include "CSCityGroundGpuInputs.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityGpuWrite.h"
#include "CSCityTerraceGpu.h"

namespace CSCity
{
namespace
{
// As the shader's CELL_SIZE.
constexpr double CSCityGround_CellCm = 3600.0;
// As the shader's TERRACE_NONE.
constexpr float CSCityGround_NoTerrace = -1e9f;
}

void FGroundGpuInputs::FillCommon(FRDGBuilder& GraphBuilder, FCSCityGroundCommon& Out) const
{
	static const TArray<FVector4f> NoPairs = { FVector4f::Zero(), FVector4f::Zero() };
	static const TArray<FVector4f> NoEdges = { FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero() };
	static const TArray<FVector4f> NoQuads = { FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero() };
	// CityEditGpu G2: a kind's rows, the tile's slice of its resident set packed on the GPU (CSCityGroundResident.h), or as packed on the CPU;
	// None with none.
	auto InputRows = [this, &GraphBuilder](EGroundInput Kind, const TArray<FVector4f>& Rows, const TArray<FVector4f>& None, const TCHAR* Name)
	{
		const FGroundInputSet* Set = Resident ? Resident->Set(Kind) : nullptr;
		if (const FRDGBufferRef Packed = Set ? PackGroundInput(GraphBuilder, *Set, ResidentKey) : nullptr) return GraphBuilder.CreateSRV(Packed);
		return CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, !Resident && Rows.Num() > 0 ? Rows : None, Name, false, true).SRV;
	};
	Out.GroundSurfaces = InputRows(EGroundInput::Surfaces, RoadSurfaces, NoQuads, TEXT("CSCityGround.Surfaces"));
	Out.GroundBorders = InputRows(EGroundInput::Borders, RoadBorders, NoPairs, TEXT("CSCityGround.Borders"));
	Out.GroundNumSurfaces = NumSurfaces();
	Out.GroundNumBorders = NumBorders();
	Out.GroundLots = InputRows(EGroundInput::Lots, Lots, NoPairs, TEXT("CSCityGround.Lots"));
	Out.GroundTerraceEdges = InputRows(EGroundInput::TerraceEdges, TerraceEdges, NoEdges, TEXT("CSCityGround.TerraceEdges"));
	// The cells: the field's copy on the GPU, bound as it is (CityEditGpu A1).
	const FTerraceBinding TerraceCells = BindTerraces(GraphBuilder, Terraces.Get());
	Out.GroundTerraceTable = TerraceCells.Table;
	Out.GroundTerracePool = TerraceCells.Pool;
	Out.GroundTerracePages = TerraceCells.Pages;
	Out.GroundPaths = InputRows(EGroundInput::Paths, Paths, NoPairs, TEXT("CSCityGround.Paths"));
	// No stairs until ListStairs lists them.
	static const TArray<uint32> NoStairCount = { 0u };
	Out.GroundStairs = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, NoQuads, TEXT("CSCityGround.NoStairs"), false, true).SRV;
	Out.GroundStairCount = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoStairCount, TEXT("CSCityGround.NoStairCount"), false, true).SRV;
	Out.GroundStairCapacity = CSCityGround_StairCapacity;
	Out.GroundStairsOn = 0u;
	const FFieldBinding Binding = BindField(GraphBuilder, Field.Get());
	Out.GroundFieldTable = Binding.Table;
	Out.GroundFieldPages = Binding.Pages;
	Out.GroundFieldBox = Binding.Box;
	Out.GroundFieldOn = Binding.On;
	Out.GroundTerraceWindow = bTerraceCells ? TerraceWindow : FIntVector4(0, 0, 0, 0);
	Out.GroundTerraceStep = TerraceStep;
	Out.GroundTerraceOn = HasTerraces() ? 1u : 0u;
	Out.GroundNumTerraceEdges = NumTerraceEdges();
	Out.GroundNumPaths = NumPaths();
	Out.GroundOrigin = FVector4f(FVector3f(Origin), 0.0f);
	Out.GroundTile = FVector4f(TileMin.X, TileMin.Y, TileSize, 0.0f);
	Out.GroundNumX = NumX;
	Out.GroundNumLots = NumLots();
	Out.GroundNumThreads = Threads();
	Out.GroundNumEdgeThreads = EdgeThreads();
	for (int32 Slot = 0; Slot < GroundSlots; Slot++)
	{
		const FBox& Box = Shape.Bounds[Slot];
		const bool bBox = Shape.bHas[Slot] && Box.IsValid;
		Out.GroundSlotMin[Slot] = bBox ? FVector4f(FVector3f(Box.Min), float(Shape.Turns[Slot])) : FVector4f::Zero();
		Out.GroundSlotSize[Slot] = bBox ? FVector4f(FVector3f(Box.GetSize()), 1.0f) : FVector4f(1.0f, 1.0f, 1.0f, Shape.bHas[Slot] ? 1.0f : 0.0f);
	}
	Out.GroundReach = float(Shape.Reach);
	Out.GroundBuildingClearance = float(Shape.BuildingClearance);
	Out.GroundRoadClearance = float(Shape.RoadClearance);
	Out.GroundMaxPropSlope = float(Shape.MaxPropSlope);
	Out.GroundAutoPlanterChance = float(Shape.AutoPlanterChance);
	Out.GroundPlanterChance = float(Shape.PlanterChance);
	Out.GroundCartChance = float(Shape.CartChance);
	Out.GroundStairRise = float(Shape.StairRise);
}

void CSCityGround_Inputs(const FGroundKitShape& Shape, const FGroundTile& Tile, FGroundGpuInputs& Job)
{
	Job.Shape = Shape;
	const FVector2D Middle = Tile.Min + FVector2D(Tile.Size * 0.5);
	Job.Origin = FVector(Middle, 0.0);
	Job.TileMin = FVector2f(FVector2D(-Tile.Size * 0.5));
	Job.TileSize = float(Tile.Size);
	Job.NumX = uint32(FMath::Max(FMath::CeilToInt32(Tile.Size / CSCityGround_CellCm), 1));
	// The roads' surfaces as they lie, and their outer edges (CSCityGround.h): all the shader knows of them.
	const TArray<FGroundSurface>& Surfaces = Tile.Surfaces;
	const TArray<FGroundBorder>& Borders = Tile.Borders;
	Job.RoadSurfaces.Reserve(Surfaces.Num() * 4);
	for (const FGroundSurface& Surface : Surfaces) for (const FVector& P : Surface.P) Job.RoadSurfaces.Add(FVector4f(FVector3f(P - Job.Origin), 0.0f));
	Job.RoadBorders.Reserve(Borders.Num() * 2);
	for (const FGroundBorder& Border : Borders)
	{
		Job.RoadBorders.Add(FVector4f(FVector3f(Border.A - Job.Origin), 0.0f));
		Job.RoadBorders.Add(FVector4f(FVector3f(Border.B - Job.Origin), 0.0f));
	}
	Job.Lots.Reserve(Tile.Lots.Num() * 2);
	for (const FGroundLot& Lot : Tile.Lots)
	{
		const FVector2D Centre = Lot.Centre - Middle;
		const FVector2D Front = Lot.Front.GetSafeNormal();
		Job.Lots.Add(FVector4f(float(Centre.X), float(Centre.Y), float(Front.X), float(Front.Y)));
		Job.Lots.Add(FVector4f(float(Lot.HalfWidth), float(Lot.HalfDepth), 0.0f, 0.0f));
	}
	Job.TerraceEdges.Reserve(Tile.TerraceEdges.Num() * 3);
	for (const FGroundTerraceEdge& Edge : Tile.TerraceEdges)
	{
		const FVector2D A = Edge.A - Middle;
		const FVector2D B = Edge.B - Middle;
		Job.TerraceEdges.Add(FVector4f(float(A.X), float(A.Y), float(B.X), float(B.Y)));
		Job.TerraceEdges.Add(FVector4f(float(Edge.Prev.X), float(Edge.Prev.Y), float(Edge.Next.X), float(Edge.Next.Y)));
		Job.TerraceEdges.Add(FVector4f(Edge.bLeft ? float(Edge.Left) : CSCityGround_NoTerrace, Edge.bRight ? float(Edge.Right) : CSCityGround_NoTerrace, 0.0f, 0.0f));
	}
	Job.Terraces = Tile.Terraces;
	Job.bTerraceCells = Tile.TerraceWindow.HasCells();
	Job.TerraceWindow = FIntVector4(Tile.TerraceWindow.First.X, Tile.TerraceWindow.First.Y, Tile.TerraceWindow.Size.X, Tile.TerraceWindow.Size.Y);
	Job.TerraceStep = float(Tile.TerraceStep);
	Job.Paths.Reserve(Tile.Paths.Num() * 2);
	for (const FGroundPath& Path : Tile.Paths)
	{
		const FVector2D A = Path.A - Middle;
		const FVector2D B = Path.B - Middle;
		Job.Paths.Add(FVector4f(float(A.X), float(A.Y), float(B.X), float(B.Y)));
		Job.Paths.Add(FVector4f(float(Path.HalfWidth), 0.0f, 0.0f, 0.0f));
	}
	// CityEditGpu G2: how many of each kind the passes read: with the inputs kept on the GPU, the tile's slices of them (FillCommon's passes pack
	// them; the tile has none of its own then), else the rows packed here.
	if (Tile.Inputs)
	{
		ensureMsgf(Tile.Size == Tile.Inputs->TileCm && Tile.Min == FVector2D(Tile.InputsKey.X * Tile.Size, Tile.InputsKey.Y * Tile.Size),
			TEXT("CSCity_Inputs: a tile on inputs kept on the GPU that is not their tile (%s, %.0f cm)"), *Tile.Min.ToString(), Tile.Size);
		Job.Resident = Tile.Inputs;
		Job.ResidentKey = Tile.InputsKey;
		for (int32 Kind = 0; Kind < GroundInputKinds; Kind++) Job.InputCounts[Kind] = Tile.Inputs->Slice(EGroundInput(Kind), Tile.InputsKey).Count;
		return;
	}
	Job.InputCounts[int32(EGroundInput::Surfaces)] = uint32(Job.RoadSurfaces.Num() / 4);
	Job.InputCounts[int32(EGroundInput::Borders)] = uint32(Job.RoadBorders.Num() / 2);
	Job.InputCounts[int32(EGroundInput::Lots)] = uint32(Job.Lots.Num() / 2);
	Job.InputCounts[int32(EGroundInput::TerraceEdges)] = uint32(Job.TerraceEdges.Num() / 3);
	Job.InputCounts[int32(EGroundInput::Paths)] = uint32(Job.Paths.Num() / 2);
}
}
