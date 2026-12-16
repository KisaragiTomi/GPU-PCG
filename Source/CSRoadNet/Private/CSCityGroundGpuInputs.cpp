#include "CSCityGroundGpuInputs.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFacade.h"
#include "CSCityGpuWrite.h"
#include "CSCityGrid.h"
#include "CSCityTerraceGpu.h"
#include "CSRoadMapGpu.h"

namespace CSCity
{
namespace
{
// As the shader's CELL_SIZE: the city's grid cell.
constexpr double CSCityGround_CellCm = GridCellCm;
// As the shader's TERRACE_NONE.
constexpr float CSCityGround_NoTerrace = -1e9f;
}

FGroundRoadRowsRdg FGroundGpuInputs::MakeRoadRows(FRDGBuilder& GraphBuilder)
{
	if (!RoadMap)
	{
		BorderThreads = 0u;
		return FGroundRoadRowsRdg();
	}
	const FVector4f Tile = GroundRoadTile(FVector2D(Origin), double(TileSize), RoadMap->Origin);
	const FUintVector2 Room(RoadRoom.X > 0u ? RoadRoom.X : GroundRoadRowsFirst, RoadRoom.Y > 0u ? RoadRoom.Y : GroundRoadRowsFirst);
	const FGroundRoadRowsRdg Rows = AddGroundRoadRowsPass(GraphBuilder, RoadMap.Get(), Tile, Room, &RoadRows, false, Enclosure.Get());
	BorderThreads = RoadRows.Room.Y;
	return Rows;
}

FGroundRoadRowsRdg FGroundGpuInputs::KeptRoadRows(FRDGBuilder& GraphBuilder)
{
	FGroundRoadRowsRdg Rows;
	if (!RoadMap || !RoadRows.Surfaces || !RoadRows.Borders || !RoadRows.Info)
	{
		BorderThreads = 0u;
		return Rows;
	}
	Rows.Surfaces = GraphBuilder.RegisterExternalBuffer(RoadRows.Surfaces, TEXT("CSCityGroundRoads.Surfaces"));
	Rows.Borders = GraphBuilder.RegisterExternalBuffer(RoadRows.Borders, TEXT("CSCityGroundRoads.Borders"));
	Rows.Info = GraphBuilder.RegisterExternalBuffer(RoadRows.Info, TEXT("CSCityGroundRoads.Info"));
	BorderThreads = FMath::Min(RoadInfo[1], RoadRows.Room.Y);
	return Rows;
}

bool FGroundGpuInputs::RoadRowsAgain()
{
	// No rows made (no road map, or nothing to count): nothing to tell or retry.
	if (!RoadMap || !RoadRows.Info) return false;
	const uint32 Quads = RoadInfo[2];
	const uint32 Pieces = RoadInfo[3];
	if (RoomSink) RoomSink->Saw(Quads, Pieces);
	if (Quads <= RoadRows.Room.X && Pieces <= RoadRows.Room.Y) return false;
	const FUintVector2 Wanted(GroundRoadRoomFor(Quads), GroundRoadRoomFor(Pieces));
	// No more room to give, or tried twice: the rows stay cut (the write tells, GroundRoadFlag).
	if (RoadRetries >= 2 || (Wanted.X <= RoadRows.Room.X && Wanted.Y <= RoadRows.Room.Y)) return false;
	RoadRetries++;
	RoadRoom = FUintVector2(FMath::Max(Wanted.X, RoadRows.Room.X), FMath::Max(Wanted.Y, RoadRows.Room.Y));
	return true;
}

bool FGroundGpuInputs::RoadRowsZ(double& OutLow, double& OutHigh) const
{
	if (!RoadMap || RoadInfo[1] == 0u) return false;
	OutLow = double(GroundRoadOrderedToFloat(RoadInfo[4]));
	OutHigh = double(GroundRoadOrderedToFloat(RoadInfo[5]));
	return FMath::IsFinite(OutLow) && FMath::IsFinite(OutHigh) && OutLow <= OutHigh;
}

void FGroundGpuInputs::FillCommon(FRDGBuilder& GraphBuilder, const FGroundRoadRowsRdg& Rows, FCSCityGroundCommon& Out) const
{
	static const TArray<FVector4f> NoPairs = { FVector4f::Zero(), FVector4f::Zero() };
	static const TArray<FVector4f> NoEdges = { FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero() };
	static const TArray<FVector4f> NoQuads = { FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero(), FVector4f::Zero() };
	// CityEditGpu G2: a kind's rows, the tile's slice of its resident set packed on the GPU (CSCityGroundResident.h), or as packed on the CPU;
	// None with none.
	auto InputRows = [this, &GraphBuilder](EGroundInput Kind, const TArray<FVector4f>& InRows, const TArray<FVector4f>& None, const TCHAR* Name)
	{
		const FGroundInputSet* Set = Resident ? Resident->Set(Kind) : nullptr;
		if (const FRDGBufferRef Packed = Set ? PackGroundInput(GraphBuilder, *Set, ResidentKey) : nullptr) return GraphBuilder.CreateSRV(Packed);
		return CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, !Resident && InRows.Num() > 0 ? InRows : None, Name, false, true).SRV;
	};
	// CityEditGpu C3 (P2): the roads the road map's rows (their counts in their info); none without them (no road map, or no rows kept).
	if (Rows.Surfaces && Rows.Borders && Rows.Info)
	{
		Out.GroundSurfaces = GraphBuilder.CreateSRV(Rows.Surfaces);
		Out.GroundBorders = GraphBuilder.CreateSRV(Rows.Borders);
		Out.GroundRoadInfo = GraphBuilder.CreateSRV(Rows.Info);
	}
	else
	{
		Out.GroundSurfaces = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, NoQuads, TEXT("CSCityGround.Surfaces"), false, true).SRV;
		Out.GroundBorders = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, NoPairs, TEXT("CSCityGround.Borders"), false, true).SRV;
		TArray<uint32> Info;
		Info.SetNumZeroed(int32(GroundRoadInfoWords));
		Out.GroundRoadInfo = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Info, TEXT("CSCityGround.RoadInfo"), false, true).SRV;
	}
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
	// CityEditGpu item 15: the plots' ground floors as they are now on the render thread (the writes asked for before this one's are in them);
	// none, a row that reads as none (CSCityLotShape.ush): every plot its rectangle.
	const FRDGBufferRef Shapes = LotShapes ? LotShapes->Read(GraphBuilder) : nullptr;
	static const TArray<FUintVector4> NoShapes = { FUintVector4(0u, 0u, 0u, 0u) };
	Out.GroundLotShapes = Shapes ? GraphBuilder.CreateSRV(Shapes) : CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, NoShapes, TEXT("CSCityGround.NoLotShapes"), false, true).SRV;
	Out.GroundLotShapesSize = Shapes ? LotShapes->Size() : 0u;
	const FFieldBinding Binding = BindField(GraphBuilder, Field.Get());
	Out.GroundFieldTable = Binding.Table;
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
	Job.Lots.Reserve(Tile.Lots.Num() * 2);
	for (const FGroundLot& Lot : Tile.Lots)
	{
		const FVector2D Centre = Lot.Centre - Middle;
		const FVector2D Front = Lot.Front.GetSafeNormal();
		Job.Lots.Add(FVector4f(float(Centre.X), float(Centre.Y), float(Front.X), float(Front.Y)));
		// CityEditGpu item 15: its ground floor's place in the pool, plus 1, as a float (exact to 2^24; 0: none), and its building's base,
		// world z as the ground's heights are (the origin is at z 0): the room under an overhang is measured from it (CSCityLotShape.ush).
		Job.Lots.Add(FVector4f(float(Lot.HalfWidth), float(Lot.HalfDepth), float(Lot.Shape + 1), float(Lot.Base)));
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
	// CityEditGpu C3 (P2): the roads, from the map, made on the GPU.
	Job.RoadMap = Tile.RoadMap;
	Job.RoadRoom = Tile.RoadRoom;
	Job.RoomSink = Tile.RoadRoomSink;
	Job.Enclosure = Tile.Enclosure;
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
	Job.InputCounts[int32(EGroundInput::Lots)] = uint32(Job.Lots.Num() / 2);
	Job.InputCounts[int32(EGroundInput::TerraceEdges)] = uint32(Job.TerraceEdges.Num() / 3);
	Job.InputCounts[int32(EGroundInput::Paths)] = uint32(Job.Paths.Num() / 2);
}
}
