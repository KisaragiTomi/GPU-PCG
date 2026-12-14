// A ground tile's inputs as the GPU takes them (CSCityGround.h): the tile and what bears on it, relative to its middle (CSCityGround_Inputs),
// and FCSCityGroundCommon, which binds them, the field's page table (only the ground props read it, for the building styles: the ground's own
// passes read nothing of the field but its terraces) and the ground passes' own parameters for every ground pass (FillCommon). The shaders
// declare them in CSCityGroundQuery.ush, the passes' own in CSCityGround.usf. Included by CSCityGround.cpp, whose writes (FGroundJob) are
// made of these inputs, and by the props' (CSCityGroundPropsWrite.cpp).
#pragma once

#include "CoreMinimal.h"
#include "CSCityGround.h"
#include "CSCityGroundResident.h"
#include "CSCityGroundRoads.h"
#include "RenderGraphBuilder.h"
#include "ShaderParameterStruct.h"

BEGIN_SHADER_PARAMETER_STRUCT(FCSCityGroundCommon, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundSurfaces)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundBorders)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundRoadInfo)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundLots)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, GroundLotShapes)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundFieldTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundTerraceEdges)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundTerraceTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundTerracePool)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundPaths)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundStairs)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundStairCount)
	SHADER_PARAMETER(uint32, GroundStairCapacity)
	SHADER_PARAMETER(uint32, GroundStairsOn)
	SHADER_PARAMETER(FIntVector4, GroundFieldBox)
	SHADER_PARAMETER(uint32, GroundFieldOn)
	SHADER_PARAMETER(FIntVector4, GroundTerraceWindow)
	SHADER_PARAMETER(FIntVector4, GroundTerracePages)
	SHADER_PARAMETER(float, GroundTerraceStep)
	SHADER_PARAMETER(uint32, GroundTerraceOn)
	SHADER_PARAMETER(uint32, GroundNumTerraceEdges)
	SHADER_PARAMETER(uint32, GroundNumPaths)
	SHADER_PARAMETER(FVector4f, GroundOrigin)
	SHADER_PARAMETER(FVector4f, GroundTile)
	SHADER_PARAMETER(uint32, GroundNumX)
	SHADER_PARAMETER(uint32, GroundNumLots)
	SHADER_PARAMETER(uint32, GroundLotShapesSize)
	SHADER_PARAMETER(uint32, GroundNumThreads)
	SHADER_PARAMETER(uint32, GroundNumEdgeThreads)
	SHADER_PARAMETER_ARRAY(FVector4f, GroundSlotMin, [CSCity::GroundSlots])
	SHADER_PARAMETER_ARRAY(FVector4f, GroundSlotSize, [CSCity::GroundSlots])
	SHADER_PARAMETER(float, GroundStairRise)
END_SHADER_PARAMETER_STRUCT()

namespace CSCity
{
// As the shader's CELL_JOBS: a cell's threads, one a quarter of a quarter of its top.
inline constexpr uint32 CSCityGround_CellJobs = 16;
// How many stairs a tile lists (the shader's STAIR_FLOAT4S float4s each), and a thread each in the edge pass.
inline constexpr uint32 CSCityGround_StairCapacity = 64;
inline constexpr uint32 CSCityGround_StairFloat4s = 4;

// A tile's inputs as the passes read them, relative to its middle, and how many threads its passes take.
struct FGroundGpuInputs
{
	FGroundKitShape Shape;
	FVector Origin = FVector::ZeroVector;
	FVector2f TileMin = FVector2f::ZeroVector;
	float TileSize = 0.0f;
	uint32 NumX = 0;
	TArray<FVector4f> Lots;
	TArray<FVector4f> TerraceEdges;
	// The terrace cells it reads: the field's copy on the GPU (CityEditGpu A1, CSCityTerraceGpu.h) within the window (first cell, how many
	// each way), with none in it no window.
	TSharedPtr<FTerraceFieldGpu> Terraces;
	FIntVector4 TerraceWindow = FIntVector4(0, 0, 0, 0);
	bool bTerraceCells = false;
	float TerraceStep = 75.0f;
	TArray<FVector4f> Paths;
	// The field's copy on the GPU: only the props' passes set it (their building styles); a ground write leaves it null.
	TSharedPtr<FFacadeFieldGpu> Field;
	// CityEditGpu item 15: the plots' ground floors (FGroundTile::LotShapes): as the field, only the props' passes set it.
	TSharedPtr<FFacadeShapePool, ESPMode::ThreadSafe> LotShapes;
	// CityEditGpu G2: the inputs kept on the GPU (FGroundTile::Inputs, CSCityGroundResident.h) and the tile's key among them: with them the
	// three arrays of rows above stay empty and FillCommon packs the tile's slices on the GPU instead. How many elements of each kind
	// (EGroundInput) the passes read, either way.
	TSharedPtr<const FGroundInputsSnapshot> Resident;
	FIntPoint ResidentKey = FIntPoint::ZeroValue;
	uint32 InputCounts[GroundInputKinds] = {};
	// CityEditGpu C3 (P2): the roads, from a road map (CSCityGroundRoads.h; null: none): made for the tile on the GPU in the graph that counts
	// (MakeRoadRows), kept for the one that writes (KeptRoadRows). RoadRoom: the room they are made with; RoomSink: the network's, told what
	// they took; RoadInfo: theirs as it came back with the counts; RoadRetries: counts run again for want of room; BorderThreads: the edge
	// passes' threads for the outer edges' pieces (the room while counting, as many as were written when writing; none without a road map).
	TSharedPtr<const CSRoad::FRoadMapGpuData> RoadMap;
	FUintVector2 RoadRoom = FUintVector2(0u, 0u);
	TSharedPtr<FGroundRoadRoom> RoomSink;
	// CityEditGpu wave 11 T: the network's enclosures the rows bind (FGroundTile::Enclosure; null: none).
	TSharedPtr<FGroundEnclosureGpu, ESPMode::ThreadSafe> Enclosure;
	FGroundRoadRows RoadRows;
	uint32 RoadInfo[GroundRoadInfoWords] = {};
	int32 RoadRetries = 0;
	uint32 BorderThreads = 0;

	// The cells' threads (GroundCellCS): CSCityGround_CellJobs a cell.
	uint32 Threads() const { return NumX * NumX * CSCityGround_CellJobs; }
	uint32 NumLots() const { return InputCounts[int32(EGroundInput::Lots)]; }
	bool HasTerraces() const { return NumTerraceEdges() > 0 || bTerraceCells; }
	uint32 NumTerraceEdges() const { return InputCounts[int32(EGroundInput::TerraceEdges)]; }
	uint32 NumPaths() const { return InputCounts[int32(EGroundInput::Paths)]; }
	uint32 StairThreads() const { return NumPaths() > 0 ? CSCityGround_StairCapacity : 0u; }
	// A thread per edge of the map's levels, per piece of the roads' outer edges (or of room for one), per piece of path, per stair it may list.
	uint32 EdgeThreads() const { return NumTerraceEdges() + BorderThreads + NumPaths() + StairThreads(); }

	// Render thread. The rows of the road map's the passes read: made into GraphBuilder and kept (the graph that counts), or those kept (the
	// graph that writes); none (all null) without a road map, when FillCommon binds no roads. Each sets BorderThreads.
	FGroundRoadRowsRdg MakeRoadRows(FRDGBuilder& GraphBuilder);
	FGroundRoadRowsRdg KeptRoadRows(FRDGBuilder& GraphBuilder);
	// Render thread, RoadInfo back: whether the rows had too little room and the count is to run again with the room they need (twice at the
	// most); the network's room told what they took.
	bool RoadRowsAgain();
	// The written pieces' lowest and highest z as RoadInfo has them (false: none, or no road map).
	bool RoadRowsZ(double& OutLow, double& OutHigh) const;

	// FCSCityGroundCommon for these inputs, uploaded into GraphBuilder, the roads Rows' (null: none): no stairs listed in it yet
	// (FGroundJob::ListStairs, CSCityGround.cpp).
	void FillCommon(FRDGBuilder& GraphBuilder, const FGroundRoadRowsRdg& Rows, FCSCityGroundCommon& Out) const;
};

// A tile's inputs, relative to its middle.
void CSCityGround_Inputs(const FGroundKitShape& Shape, const FGroundTile& Tile, FGroundGpuInputs& Job);
}
