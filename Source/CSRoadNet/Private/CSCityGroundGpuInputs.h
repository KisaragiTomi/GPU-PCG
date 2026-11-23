// A ground tile's inputs as the GPU takes them (CSCityGround.h): the tile and what bears on it, relative to its middle (CSCityGround_Inputs),
// and FCSCityGroundCommon, which binds them, the field and the ground passes' own parameters for every ground pass (FillCommon). The shaders
// declare them in CSCityGroundQuery.ush, the passes' own in CSCityGround.usf. Included by CSCityGround.cpp, whose writes (FGroundJob) are
// made of these inputs.
#pragma once

#include "CoreMinimal.h"
#include "CSCityGround.h"
#include "CSCityGroundResident.h"
#include "RenderGraphBuilder.h"
#include "ShaderParameterStruct.h"

BEGIN_SHADER_PARAMETER_STRUCT(FCSCityGroundCommon, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundSurfaces)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundBorders)
	SHADER_PARAMETER(uint32, GroundNumSurfaces)
	SHADER_PARAMETER(uint32, GroundNumBorders)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundLots)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundFieldTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, GroundFieldPages)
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
	SHADER_PARAMETER(uint32, GroundNumThreads)
	SHADER_PARAMETER(uint32, GroundNumEdgeThreads)
	SHADER_PARAMETER_ARRAY(FVector4f, GroundSlotMin, [CSCity::GroundSlots])
	SHADER_PARAMETER_ARRAY(FVector4f, GroundSlotSize, [CSCity::GroundSlots])
	SHADER_PARAMETER(float, GroundReach)
	SHADER_PARAMETER(float, GroundBuildingClearance)
	SHADER_PARAMETER(float, GroundRoadClearance)
	SHADER_PARAMETER(float, GroundMaxPropSlope)
	SHADER_PARAMETER(float, GroundAutoPlanterChance)
	SHADER_PARAMETER(float, GroundPlanterChance)
	SHADER_PARAMETER(float, GroundCartChance)
	SHADER_PARAMETER(float, GroundStairRise)
END_SHADER_PARAMETER_STRUCT()

namespace CSCity
{
// As the shader's CELL_JOBS: a cell's threads, 16 for its top (CELL_ROOTS) and one per 6 m square of its free ground (PROP_SQUARES²).
inline constexpr uint32 CSCityGround_CellJobs = 16 + 6 * 6;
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
	// The roads' surfaces, 4 float4s a quad (its corners round it), and their outer edges, 2 a piece (its ends).
	TArray<FVector4f> RoadSurfaces;
	TArray<FVector4f> RoadBorders;
	TArray<FVector4f> Lots;
	TArray<FVector4f> TerraceEdges;
	// The terrace cells it reads: the field's copy on the GPU (CityEditGpu A1, CSCityTerraceGpu.h) within the window (first cell, how many
	// each way), with none in it no window.
	TSharedPtr<FTerraceFieldGpu> Terraces;
	FIntVector4 TerraceWindow = FIntVector4(0, 0, 0, 0);
	bool bTerraceCells = false;
	float TerraceStep = 75.0f;
	TArray<FVector4f> Paths;
	TSharedPtr<FFacadeFieldGpu> Field;
	// CityEditGpu G2: the inputs kept on the GPU (FGroundTile::Inputs, CSCityGroundResident.h) and the tile's key among them: with them the
	// five arrays of rows above stay empty and FillCommon packs the tile's slices on the GPU instead. How many elements of each kind
	// (EGroundInput) the passes read, either way.
	TSharedPtr<const FGroundInputsSnapshot> Resident;
	FIntPoint ResidentKey = FIntPoint::ZeroValue;
	uint32 InputCounts[GroundInputKinds] = {};

	// The cells' threads (GroundCellCS): CSCityGround_CellJobs a cell.
	uint32 Threads() const { return NumX * NumX * CSCityGround_CellJobs; }
	uint32 NumSurfaces() const { return InputCounts[int32(EGroundInput::Surfaces)]; }
	uint32 NumBorders() const { return InputCounts[int32(EGroundInput::Borders)]; }
	uint32 NumLots() const { return InputCounts[int32(EGroundInput::Lots)]; }
	bool HasTerraces() const { return NumTerraceEdges() > 0 || bTerraceCells; }
	uint32 NumTerraceEdges() const { return InputCounts[int32(EGroundInput::TerraceEdges)]; }
	uint32 NumPaths() const { return InputCounts[int32(EGroundInput::Paths)]; }
	uint32 StairThreads() const { return NumPaths() > 0 ? CSCityGround_StairCapacity : 0u; }
	// A thread per edge of the map's levels, per piece of the roads' outer edges, per piece of path, per stair it may list.
	uint32 EdgeThreads() const { return NumTerraceEdges() + NumBorders() + NumPaths() + StairThreads(); }

	// FCSCityGroundCommon for these inputs, uploaded into GraphBuilder: no stairs listed in it yet (FGroundJob::ListStairs, CSCityGround.cpp).
	void FillCommon(FRDGBuilder& GraphBuilder, FCSCityGroundCommon& Out) const;
};

// A tile's inputs, relative to its middle.
void CSCityGround_Inputs(const FGroundKitShape& Shape, const FGroundTile& Tile, FGroundGpuInputs& Job);
}
