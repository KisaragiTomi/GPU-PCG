#include "CSCityLotsGpu.h"

#include "Algo/Unique.h"
#include "CSCityAirLotsGpu.h"
#include "ComputeShaderGenerateHelper.h"
#include "CSCityFacade.h"
#include "CSCityFieldBuildingMaps.h"
#include "CSCityGpuWrite.h"
#include "CSCityGround.h"
#include "CSCityLotHints.h"
#include "CSCityLotsInterior.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSCityTerraceGpu.h"
#include "CSRoadGpuGeometry.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/World.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Hash/CityHash.h"
#include "Misc/FileHelper.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"
#include "UObject/UObjectIterator.h"

// The passes of CSCityLots.usf (CSCityLotsGpu.h), each its own LOTS_PASS.
class FCSCityLotsGridScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsGridScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsGridScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsGridCountsIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsGridOffsetsRW)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 2);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsGridScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsGridScanCS", SF_Compute);

class FCSCityLotsDeriveCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsDeriveCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsDeriveCS, FGlobalShader);

	// CityEditGpu wave 12 D1 (CSCityLotsGpu.h, Seat): 1 seats every piece it writes (CSCity.LotsSeatInDerive). A permutation, so that the 0 one
	// stays the code it was (a uniform choosing between them leaves both the extra groupshared, and lets what the seat reads reach the columns'
	// code both share).
	class FSeatDim : SHADER_PERMUTATION_BOOL("LOTS_SEAT");
	// CityEditGpu wave 12 D2 (CSCityLotsGpu.h, Decoupled): 1 hides the street rows whose roads left them and lets street pieces push interior
	// fronts back (CSCity.LotsBaseDecoupled); always with FSeatDim 1.
	class FDecoupledDim : SHADER_PERMUTATION_BOOL("LOTS_DECOUPLED");
	// CityEditGpu wave 12 D6a (CSCityLotsGpu.h, Projected): 1 projects the interior layer's pieces onto the roads' setback lines in two stages
	// (LotsProjectStage), the street layer's none (CSCity.LotsProjectToRoads); always with FDecoupledDim 1.
	class FProjectDim : SHADER_PERMUTATION_BOOL("LOTS_PROJECT");
	using FPermutationDomain = TShaderPermutationDomain<FSeatDim, FDecoupledDim, FProjectDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(float, LotsInvCell)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsBase)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsAux)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsDerived)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsOut)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsCandidates)
		SHADER_PARAMETER(uint32, LotsNumCandidates)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsCountIn)
		SHADER_PARAMETER(uint32, LotsCountAt)
		SHADER_PARAMETER(uint32, LotsGroupsX)
		SHADER_PARAMETER(uint32, LotsBaseMode)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsReserved)
		SHADER_PARAMETER(uint32, LotsNumReserved)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsPaths)
		SHADER_PARAMETER(uint32, LotsNumPaths)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsTerraceTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsTerracePool)
		SHADER_PARAMETER(FIntVector4, LotsTerracePages)
		SHADER_PARAMETER(uint32, LotsTerraceOn)
		SHADER_PARAMETER(float, LotsTerraceStep)
		SHADER_PARAMETER(FIntPoint, LotsOriginTerraceCell)
		SHADER_PARAMETER(FVector4f, LotsTileFrame)
		SHADER_PARAMETER(FIntVector4, LotsTileOrigin)
		SHADER_PARAMETER(FVector4f, LotsSizes)
		SHADER_PARAMETER(FVector4f, LotsSizes2)
		// CityEditGpu wave 8 L8: the building maps' storeys (CSCityFieldBuildingMaps.h).
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsBuildingCells)
		SHADER_PARAMETER(FIntVector4, LotsBuildingBox)
		SHADER_PARAMETER(uint32, LotsBuildingOn)
		SHADER_PARAMETER(FIntPoint, LotsBuildingOriginCell)
		SHADER_PARAMETER(float, LotsStoreyHeight)
		// CityEditGpu wave 9 L8: the interior layer's rows (CSCityLotsInterior.h), and the street layer's pieces that cut them.
		SHADER_PARAMETER(FVector4f, LotsInterior)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsStreetOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsStreetItems)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsStreetEntries)
		SHADER_PARAMETER(uint32, LotsStreetCapacity)
		SHADER_PARAMETER(uint32, LotsStreetOn)
		SHADER_PARAMETER(uint32, LotsOutBase)
		// CityEditGpu P8: the roads from the road map (CSRoadMapGpu.h), and each prefab's clearance by the map's id (FLotsRoadSource).
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, LotsClearance)
		SHADER_PARAMETER(uint32, LotsNumClearance)
		SHADER_PARAMETER(float, LotsRoadReachMax)
		// CityEditGpu wave 12 D1 (FSeatDim 1): the ground the pieces are seated on (FLotsGroundPlace: CSCityLotsTerrain.ush's, the layout's
		// names), whether it is the snapshot's terrain (else the network's plane).
		SHADER_PARAMETER(uint32, LotsSeatTerrain)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTerrainPlayable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTerrainWorld)
		SHADER_PARAMETER(FVector4f, LayoutTerrainPlayableOffsetSize)
		SHADER_PARAMETER(FVector4f, LayoutTerrainWorldOffsetSize)
		SHADER_PARAMETER(FIntVector4, LayoutTerrainDims)
		SHADER_PARAMETER(FVector2f, LayoutTerrainHeightScaleOffset)
		SHADER_PARAMETER(FVector4f, LayoutToUnity)
		SHADER_PARAMETER(FVector4f, LayoutToUnity2)
		SHADER_PARAMETER(FVector4f, LayoutWorldZ)
		// CityEditGpu wave 12 D2 (FDecoupledDim 1): the street rows hidden while their roads have left them (ascending), how many.
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsHidden)
		SHADER_PARAMETER(uint32, LotsNumHidden)
		// CityEditGpu wave 12 D6a (FProjectDim 1): the stage (1 the records alone, 2 the pieces), the records stage 1 writes and stage 2 reads (a
		// stand-in bound the other way), how far an edge is pushed at most and what the obstacles round a plot and the records are grown by.
		SHADER_PARAMETER(uint32, LotsProjectStage)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsProjectRW)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsProjectIn)
		SHADER_PARAMETER(FVector4f, LotsProject)
		// CityBitmapLayout_Plan.md step 1 (CSCityLotCells.h): the drawn shapes' pool (a stand-in with LotsCellsOn 0), its words.
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsCellsRW)
		SHADER_PARAMETER(uint32, LotsCellsOn)
		SHADER_PARAMETER(uint32, LotsCellsWords)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		const FPermutationDomain Permutation(Parameters.PermutationId);
		if (Permutation.Get<FDecoupledDim>() && !Permutation.Get<FSeatDim>()) return false;
		if (Permutation.Get<FProjectDim>() && !Permutation.Get<FDecoupledDim>()) return false;
		return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
	}
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 4);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsDeriveCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsDeriveCS", SF_Compute);

class FCSCityLotsTilePrintCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsTilePrintCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsTilePrintCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsPrintCandidates)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsDerivedIn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsOrder)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint2>, LotsTileIndex)
		SHADER_PARAMETER(FIntVector4, LotsIndexRect)
		SHADER_PARAMETER(int32, LotsRadius)
		SHADER_PARAMETER(uint32, LotsNumCandidates)
		SHADER_PARAMETER(uint32, LotsGroupsX)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldTable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldPages)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsFieldStyles)
		SHADER_PARAMETER(FIntVector4, LotsFieldBox)
		SHADER_PARAMETER(uint32, LotsFieldOn)
		SHADER_PARAMETER(uint32, LotsFieldStylesOn)
		SHADER_PARAMETER(FIntPoint, LotsOriginFieldCell)
		SHADER_PARAMETER(FUintVector4, LotsSeeds)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsPrints)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsPayloads)
		// CityBitmapLayout_Plan.md step 1: the drawn shapes' pool, whose cut shapes' hashes a shaped piece's fingerprint takes (a stand-in with
		// LotsCellsWords 0).
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsCellsIn)
		SHADER_PARAMETER(uint32, LotsCellsWords)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 5);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsTilePrintCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsTilePrintCS", SF_Compute);

// CityBitmapLayout_Plan.md step 1. Tests (FLotsGpu::AttachCellsForTest): base rows given the drawn shapes a pool holds, a thread a row.
class FCSCityLotsCellsAttachCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsCellsAttachCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsCellsAttachCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsBaseRW)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsCellsRefs)
		SHADER_PARAMETER(uint32, LotsNumCellsRefs)
		SHADER_PARAMETER(uint32, LotsNumRows)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 8);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsCellsAttachCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsCellsAttachCS", SF_Compute);

class FCSCityLotsStreetCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsStreetCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsStreetCountCS, FGlobalShader);

	// CityEditGpu wave 12 D6a (CSCityLotsGpu.h, Projected): 1 bins a projected derive's stage 1 records (LotsDerivedIn holds them, an entry a
	// record), as LOTS_PROJECT 1 of the derive reads them.
	class FProjectDim : SHADER_PERMUTATION_BOOL("LOTS_PROJECT");
	using FPermutationDomain = TShaderPermutationDomain<FProjectDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsDerivedIn)
		SHADER_PARAMETER(uint32, LotsStreetFirst)
		SHADER_PARAMETER(uint32, LotsStreetNumEntries)
		SHADER_PARAMETER(float, LotsStreetGrow)
		SHADER_PARAMETER(float, LotsInvCell)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsStreetCounts)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 6);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsStreetCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsStreetCountCS", SF_Compute);

class FCSCityLotsStreetFillCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityLotsStreetFillCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityLotsStreetFillCS, FGlobalShader);

	// CityEditGpu wave 12 D6a: as FCSCityLotsStreetCountCS's (no entry written: an item names its record).
	class FProjectDim : SHADER_PERMUTATION_BOOL("LOTS_PROJECT");
	using FPermutationDomain = TShaderPermutationDomain<FProjectDim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, LotsDerivedIn)
		SHADER_PARAMETER(uint32, LotsStreetFirst)
		SHADER_PARAMETER(uint32, LotsStreetNumEntries)
		SHADER_PARAMETER(float, LotsStreetGrow)
		SHADER_PARAMETER(float, LotsInvCell)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LotsStreetOffsets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsStreetCursor)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, LotsStreetItemsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, LotsStreetEntriesRW)
		SHADER_PARAMETER(uint32, LotsStreetCapacity)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("LOTS_PASS"), 7);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityLotsStreetFillCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityLots.usf", "LotsStreetFillCS", SF_Compute);

namespace CSCity
{
namespace
{
// The four switches of package D are 1 by default since the user's ruling of 2026-12-11 (CSCityLotsGpu.h); 0 keeps the code they replace.
TAutoConsoleVariable<int32> CVarCSCityLotsSeatInDerive(
	TEXT("CSCity.LotsSeatInDerive"),
	1,
	TEXT("1 (the default): the derive seats every piece it writes on the ground where it now stands, on the roads it faces (CSCityLotsGpu.h, Seat; ")
	TEXT("CityEditGpu wave 12 D1). 0: the pieces keep the heights their base plots were laid out with, bit for bit as before. A network derives every ")
	TEXT("base plot again at its next build after it flips."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityLotsBaseDecoupled(
	TEXT("CSCity.LotsBaseDecoupled"),
	1,
	TEXT("1 (the default): the batch buildings' base has nothing to do with the roads (CSCityLotsGpu.h, Decoupled; CityEditGpu wave 12 D2): the interior ")
	TEXT("layer over Lots.BaseArea (the level's first network given a default square of Lots.BaseSide about its roads if not set), the street layer laid out along the roads as they are ")
	TEXT("once edits settle, the derive seating every piece and hiding the street plots a dragged road left. 0: the base coupled to the roads as ")
	TEXT("before, bit for bit. A network lays its base out afresh at its next build after it flips."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityLotsFacingField(
	TEXT("CSCity.LotsFacingField"),
	1,
	TEXT("1 (the default): the interior layer (the decoupled base, or Lots.bInterior's) follows the facing map (CSCityLotsGpu.h, Facing; CityEditGpu ")
	TEXT("wave 12 D3): lines traced on the GPU along the directions painted (Lots.FieldAngle + 90 where none is), the world in 256 m tiles laid out ")
	TEXT("again a tile and its rings at a time as the maps change, every plot on its line's one side facing the way painted, none where the density ")
	TEXT("map paints no-build. 0: the interior layer's waves as before, bit for bit. A network lays its base out afresh at its next build after it flips."),
	ECVF_Default);

TAutoConsoleVariable<int32> CVarCSCityLotsProjectToRoads(
	TEXT("CSCity.LotsProjectToRoads"),
	1,
	TEXT("1 (the default), with CSCity.LotsBaseDecoupled 1 and a base over an area (Lots.BaseArea; the level's first network given a default ")
	TEXT("square of Lots.BaseSide about its roads if not set): the street layer has no plots, and the base's plots near a road are cut or pushed to its setback line (CSCityLotsGpu.h, ")
	TEXT("Projected; CityEditGpu wave 12 D6a): an edge a road reaches into is cut back to it, one within a Gap and the least depth of a ground road ")
	TEXT("with plots along it is pushed on to it where no other plot is in the way, each plot built as the rectangle inscribed in what is left, ")
	TEXT("facing the road. A network with no area keeps its street layer. 0: the street layer as before, bit for bit. A network lays its base out ")
	TEXT("afresh at its next build after it flips."),
	ECVF_Default);

// CityEditGpu_Plan.md item 17 (the user's ruling of 2026-12-14): 1 by default; 0 keeps the base laid over unpainted cells as before.
TAutoConsoleVariable<int32> CVarCSCityLotsBasePaintedOnly(
	TEXT("CSCity.LotsBasePaintedOnly"),
	1,
	TEXT("1 (the default), with CSCity.LotsBaseDecoupled 1, CSCity.LotsFacingField 1 and a base over an area: the base lies only over the building ")
	TEXT("cells painted on any of the four building maps (CSCityLotsGpu.h, PaintedOnly; a level with no maps painted has no base): a cell with ")
	TEXT("nothing painted is no-build to it, a facing slot over one unused and no plot pushed onto a road over one. The box (Lots.BaseArea) only ")
	TEXT("bounds it from outside; the density map's no-build still takes it off painted cells. 0: unpainted cells laid out as fully dense, as before. ")
	TEXT("A network lays its base out afresh at its next build after it flips."),
	ECVF_Default);

// Tests (CSCityLotsRelistTests.cpp): less room in a relayout's lists than it works out (FLotsGpu::Reslot), so that one that changes more rows
// than that falls back on reading every row back (FLotsGpu::Relist). Room it would never run out of otherwise: its bound counts every row it
// may change.
TAutoConsoleVariable<int32> CVarCSCityLotsRelayoutListCap(
	TEXT("CSCity.LotsRelayoutListCap"),
	0,
	TEXT("Tests: above 0, the most rows each layer's list has room for when part of a base is laid out again (FLotsGpu::Reslot: the building ")
	TEXT("maps, or a reslot); one that changes more reads every row back instead (FLotsGpu::Relist). 0 (the default): the room it works out."),
	ECVF_Default);

// CityEditGpu wave 12 D5 (CSCity.LotsReport, at the end of this file): the bytes the plots' jobs have read back from the GPU since the editor
// started and how many reads, counted as their copies are added (render thread).
std::atomic<uint64> CSCityLots_ReadbackBytes { 0 };
std::atomic<uint64> CSCityLots_Readbacks { 0 };

// CityEditGpu wave 12 D6a (CSCity.LotsReport): the projected derives' pieces read back since the editor started, counted as each derive's
// list is looked at (render thread; CSCityLotsGpu.h's FLotPiece flags): the pieces, those moved, those pushed, those crowded, those at each
// fallback level (1 to 3), those kept for too many obstacles.
enum class ECSCityLots_ProjectCount : uint8 { Pieces, Moved, Pushed, Crowded, Level1, Level2, Level3, Overflows, Num };
std::atomic<uint64> CSCityLots_ProjectCounts[uint8(ECSCityLots_ProjectCount::Num)];

void CSCityLots_NoteProjected(const FLotPiece& Piece)
{
	auto Add = [](ECSCityLots_ProjectCount Count) { CSCityLots_ProjectCounts[uint8(Count)].fetch_add(1, std::memory_order_relaxed); };
	Add(ECSCityLots_ProjectCount::Pieces);
	if ((Piece.Flags & (1u << 5)) != 0u) Add(ECSCityLots_ProjectCount::Moved);
	if ((Piece.Flags & (0xFu << 10)) != 0u) Add(ECSCityLots_ProjectCount::Pushed);
	if ((Piece.Flags & (1u << 16)) != 0u) Add(ECSCityLots_ProjectCount::Crowded);
	const uint32 Level = (Piece.Flags >> 14) & 3u;
	if (Level > 0u) Add(ECSCityLots_ProjectCount(uint8(ECSCityLots_ProjectCount::Level1) + Level - 1u));
	if ((Piece.Flags & 16u) != 0u) Add(ECSCityLots_ProjectCount::Overflows);
}

void CSCityLots_NoteReadback(uint64 Bytes)
{
	CSCityLots_ReadbackBytes.fetch_add(Bytes, std::memory_order_relaxed);
	CSCityLots_Readbacks.fetch_add(1, std::memory_order_relaxed);
}

// The layouts (uint4 rows), as the shader's LOTS_*_STRIDE.
constexpr uint32 CSCityLots_BaseStride = 8;
constexpr uint32 CSCityLots_AuxStride = 9;
constexpr uint32 CSCityLots_PieceStride = 7;
constexpr uint32 CSCityLots_ReservedStride = 5;
constexpr uint32 CSCityLots_PathStride = 2;
constexpr uint32 CSCityLots_StreetStride = 3;
// CityEditGpu wave 12 D6a: a piece's stage 1 record (LOTS_PROJECT_STRIDE).
constexpr uint32 CSCityLots_ProjectStride = 5;
constexpr uint32 CSCityLots_Buckets = 512u * 512u;
constexpr int32 CSCityLots_MaxCorners = 8;
// How far in from a corner the terraces under a plot are read (the site rule's inset, CSCitySiteGpu.h).
constexpr double CSCityLots_TerraceInset = 30.0;

uint32 CSCityLots_Bits(double Value)
{
	const float Single = float(Value);
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &Single, sizeof(Out));
	return Out;
}

double CSCityLots_Float(uint32 Bits)
{
	float Single = 0.0f;
	FMemory::Memcpy(&Single, &Bits, sizeof(Single));
	return double(Single);
}

FUintVector4 CSCityLots_Row(double A, double B, double C, double D)
{
	return FUintVector4(CSCityLots_Bits(A), CSCityLots_Bits(B), CSCityLots_Bits(C), CSCityLots_Bits(D));
}

FRDGBufferSRVRef CSCityLots_None4(FRDGBuilder& GraphBuilder, const TCHAR* Name)
{
	static const TArray<FUintVector4> Zero = { FUintVector4(0u, 0u, 0u, 0u) };
	return CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Zero, Name, false, true).SRV;
}

FRDGBufferSRVRef CSCityLots_None1(FRDGBuilder& GraphBuilder, const TCHAR* Name)
{
	static const TArray<uint32> Zero = { 0u, 0u };
	return CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Zero, Name, false, true).SRV;
}

// CityEditGpu P8: no prefab's clearance (FLotsRoadSource).
FRDGBufferSRVRef CSCityLots_NoClearance(FRDGBuilder& GraphBuilder)
{
	static const TArray<FVector4f> Zero = { FVector4f(0.0f, 0.0f, 0.0f, 0.0f) };
	return CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Zero, TEXT("CSCityLots.NoClearance"), false, true).SRV;
}

// A piece as the shader writes it (LOTS_PIECE_STRIDE rows, CSCityLots.usf's LotsWritePiece), back in the world.
bool CSCityLots_Piece(const uint32* Row, const FVector2D& Origin, FLotPiece& Out)
{
	// Its seventh row's z: its corners' count, its cut shape above them (CSCityLots.usf's LOTS_PIECE_CORNERS, LOTS_PIECE_CELLS_SHIFT).
	const uint32 Corners = Row[26] & 0xFu;
	if (Corners == 0u) return false;
	auto F = [Row](int32 Word) { return CSCityLots_Float(Row[Word]); };
	FLot& Lot = Out.Lot;
	Lot.Corners.Reset();
	for (int32 I = 0; I < FMath::Min<int32>(int32(Corners), 4); I++) Lot.Corners.Add(FVector2D(F(I * 2), F(I * 2 + 1)) + Origin);
	Lot.Centre = FVector2D(F(8), F(9)) + Origin;
	Lot.Front = FVector2D(F(10), F(11));
	Lot.Width = F(12);
	Lot.Depth = F(13);
	Lot.Base = F(14);
	Lot.Height = F(15);
	Lot.FrontHeightStart = F(16);
	Lot.FrontHeightEnd = F(17);
	Lot.FrontRoom = F(18);
	Lot.Drop = F(19);
	Lot.DropX = F(20);
	Lot.DropY = F(21);
	Lot.Id = uint64(Row[22]) | (uint64(Row[23]) << 32);
	Out.Tile = FIntPoint(int32(Row[24]), int32(Row[25]));
	Out.Flags = Row[27];
	Lot.Cells = Row[26] >> 4;
	return true;
}

// What the derive pass takes of the frame and the settings.
struct FCSCityLots_Shape
{
	FVector4f TileFrame = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FIntVector4 TileOrigin = FIntVector4(0, 0, 0, 0);
	FVector4f Sizes = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f Sizes2 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f Interior = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FIntPoint OriginTerraceCell = FIntPoint::ZeroValue;
};

FCSCityLots_Shape CSCityLots_ShapeOf(const FLotsTileFrame& Frame, const FLotsGpuSettings& Settings)
{
	FCSCityLots_Shape Out;
	Out.TileFrame = Frame.GpuFrame();
	Out.TileOrigin = Frame.GpuOrigin();
	Out.Sizes = FVector4f(float(Settings.MinWidth), float(Settings.MinDepth), float(Settings.Gap), float(Settings.FrontReach));
	Out.Sizes2 = FVector4f(float(Settings.SlantWidth), Settings.bPlinth ? 1.0f : 0.0f, float(LotPathClearance), float(CSCityLots_TerraceInset));
	// An interior row's reach in front, and how many of LayoutLots' slants (a quarter apart) each way of flat its pieces' backs may take.
	const double Slopes = FMath::Clamp(FMath::FloorToDouble(FMath::Max(Settings.InteriorSlant, 0.0) / 0.25 + 1e-6), 0.0, 6.0);
	Out.Interior = FVector4f(float(Settings.InteriorReach), float(Slopes), 0.0f, 0.0f);
	Out.OriginTerraceCell = FIntPoint(FMath::RoundToInt32(Frame.Origin.X / TerraceCellCm), FMath::RoundToInt32(Frame.Origin.Y / TerraceCellCm));
	return Out;
}

}

bool LotsSeatInDerive()
{
	return CVarCSCityLotsSeatInDerive.GetValueOnAnyThread() != 0;
}

bool LotsBaseDecoupled()
{
	return CVarCSCityLotsBaseDecoupled.GetValueOnAnyThread() != 0;
}

bool LotsFacingField()
{
	return CVarCSCityLotsFacingField.GetValueOnAnyThread() != 0;
}

bool LotsProjectToRoads()
{
	return CVarCSCityLotsProjectToRoads.GetValueOnAnyThread() != 0;
}

bool LotsBasePaintedOnly()
{
	return CVarCSCityLotsBasePaintedOnly.GetValueOnAnyThread() != 0;
}

int32 LotsGridCells(const FVector2D& RelMin, const FVector2D& RelMax)
{
	const int64 X = FMath::FloorToInt64(RelMax.X / LotsGridCellCm) - FMath::FloorToInt64(RelMin.X / LotsGridCellCm) + 2;
	const int64 Y = FMath::FloorToInt64(RelMax.Y / LotsGridCellCm) - FMath::FloorToInt64(RelMin.Y / LotsGridCellCm) + 2;
	return int32(FMath::Clamp<int64>(X * Y, 1, 1 << 20));
}

bool PackPolygonRows(const FPolygon& Polygon, double GrowBy, const FVector2D& Origin, TArray<FUintVector4>& Out, FVector2D& OutRelMin, FVector2D& OutRelMax, uint32 Kind)
{
	if (Polygon.Num() < 3) return false;
	FPolygon Kept = Grow(Polygon, GrowBy);
	if (Kept.Num() > CSCityLots_MaxCorners)
	{
		const FBlock Box = HullBlock(Kept, 0.0, 0.0);
		const FVector2D Middle(Box.Base);
		const FVector2D Out2 = Box.Front.GetSafeNormal();
		const FVector2D Along(Out2.Y, -Out2.X);
		const FVector2D HX = Along * (Box.Width * 0.5);
		const FVector2D HY = Out2 * (Box.Depth * 0.5);
		Kept = { Middle - HX - HY, Middle + HX - HY, Middle + HX + HY, Middle - HX + HY };
	}
	const int32 Count = FMath::Min(Kept.Num(), CSCityLots_MaxCorners);
	Out.Add(FUintVector4(uint32(Count), Kind, 0u, 0u));
	FVector2D Points[CSCityLots_MaxCorners];
	OutRelMin = FVector2D(TNumericLimits<double>::Max());
	OutRelMax = FVector2D(TNumericLimits<double>::Lowest());
	for (int32 I = 0; I < CSCityLots_MaxCorners; I++)
	{
		Points[I] = I < Count ? Kept[I] - Origin : FVector2D::ZeroVector;
		if (I >= Count) continue;
		OutRelMin = FVector2D::Min(OutRelMin, Points[I]);
		OutRelMax = FVector2D::Max(OutRelMax, Points[I]);
	}
	for (int32 I = 0; I < CSCityLots_MaxCorners; I += 2) Out.Add(CSCityLots_Row(Points[I].X, Points[I].Y, Points[I + 1].X, Points[I + 1].Y));
	return true;
}

// The plots' buffers, render thread only (CSCityLotsGpu.h). A row of Base, Aux and Derived is a candidate address of a layout (NumLots of
// them, the base's rows: the interior layer's InteriorRows first, then the street layer's), its plot's or none; Registry each row's (has a plot,
// base tile); Order the rows with a plot by base tile, TileIndex where each base tile's rows start in it. Each layout's inputs, slots and
// candidates (Layout the street layer's, InteriorLayout the interior layer's), and the road map as it was when the street layer was last
// packed (R0: the base, or the last reslot; what every street candidate was laid out among, so what a street row laid out again has its
// columns kept among), for laying parts of it out again.
class FLotsGpuData
{
public:
	TRefCountPtr<FRDGPooledBuffer> Base;
	TRefCountPtr<FRDGPooledBuffer> Aux;
	TRefCountPtr<FRDGPooledBuffer> Derived;
	TRefCountPtr<FRDGPooledBuffer> Registry;
	TRefCountPtr<FRDGPooledBuffer> Order;
	TRefCountPtr<FRDGPooledBuffer> TileIndex;
	FLotsLayoutResident Layout;
	FLotsLayoutResident InteriorLayout;
	// CityEditGpu P8: R0, the road map's records copied when the street layer was packed, with the grid the map had made of them (each update
	// makes a new one) and its nodes as they were (a node item is never read). None: no road.
	TSharedPtr<CSRoad::FRoadMapGpuData> BaseMap;
	uint32 NumLots = 0;
	uint32 InteriorRows = 0;
	FIntVector4 IndexRect = FIntVector4(0, 0, 0, 0);
	// CityBitmapLayout_Plan.md step 1 (CSCityLotCells.h): the drawn shapes' pool, its words (none: no row has a shape). The derives write their
	// pieces' cut shapes into it.
	TRefCountPtr<FRDGPooledBuffer> Cells;
	uint32 CellsWords = 0;
};

namespace
{
// What the derive pass reads besides the rows it derives (FLotsGpu's, as a job took them).
struct FCSCityLots_Obstacles
{
	TArray<FUintVector4> Reserved;
	int32 NumReserved = 0;
	TArray<FUintVector4> Paths;
	int32 NumPaths = 0;
	TSharedPtr<FTerraceFieldGpu> Terraces;
	double TerraceStep = 75.0;
	TSharedPtr<FBuildingMapsGpu> BuildingMaps;
	double StoreyHeight = 400.0;
	FLotsTileFrame Frame;
	FLotsGpuSettings Settings;
	// CityLotEdit: the field's manual buildings, their rows after Reserved's (FLotsGpu::SetManual).
	TSharedPtr<FManualLotsGpu::FRender, ESPMode::ThreadSafe> Manual;
	// CityEditGpu P8: where the roads are read from (FLotsGpu::SetRoadSource).
	FLotsRoadSource Roads;
	// CityEditGpu wave 12 D1: whether the derive seats its pieces (CSCity.LotsSeatInDerive: the shader's LOTS_SEAT 1), on the ground as the
	// street layer was laid out on it (its Place).
	bool bSeat = false;
	FLotsGroundPlace SeatGround;
	// CityEditGpu wave 12 D2: whether the base is decoupled (CSCity.LotsBaseDecoupled: the shader's LOTS_DECOUPLED 1, seated only), and the
	// street rows it hides while their roads have left them (FLotsGpu::SetHidden, ascending).
	bool bDecoupled = false;
	TArray<uint32> Hidden;
	// CityEditGpu wave 12 D6a: whether the derive projects (CSCity.LotsProjectToRoads: the shader's LOTS_PROJECT 1, decoupled only);
	// CityEditGpu_Plan.md item 17, whether its pushes keep off the cells with nothing painted (CSCity.LotsBasePaintedOnly: LotsProject.z 1).
	bool bProject = false;
	bool bPaintedOnly = false;
	// CityBitmapLayout_Plan.md step 1 (CSCityLotCells.h): the drawn shapes' pool as a derive's graph has it registered (FLotsGpuData::Cells; set
	// on the render thread as a job runs, none in a pass of Mode 2 or with no pool: a stand-in, LotsCellsOn 0), its words.
	FRDGBufferRef Cells = nullptr;
	uint32 CellsWords = 0;
};

// Rows to derive as a list made on the GPU (a relayout's changed rows): at most Capacity of them, their count Counts[CountAt].
struct FCSCityLots_GpuList
{
	FRDGBufferSRVRef Rows = nullptr;
	uint32 Capacity = 0;
	FRDGBufferRef Counts = nullptr;
	uint32 CountAt = 0;
};

// The street layer's pieces as they now stand (CityEditGpu wave 9 L8), each grown by a Gap and binned for the interior layer's rows, which
// they cut: the grid (LotsGridScanCS's offsets) and each piece's grown corners (CSCityLots.usf's LOTS_STREET_STRIDE rows).
struct FCSCityLots_StreetGrid
{
	FRDGBufferSRVRef Offsets = nullptr;
	FRDGBufferSRVRef Items = nullptr;
	FRDGBufferSRVRef Entries = nullptr;
	uint32 Capacity = 1;
};

// Entries items of Source binned (count, offsets, fill), each grown by Grow, with room for as many cells as an item Span wide each way can take:
// the street layer's pieces (Source the current set, First the first of them), or a projected derive's stage 1 records (bProject, CityEditGpu
// wave 12 D6a: Source the records, First 0; no entry written, an item names its record).
FCSCityLots_StreetGrid CSCityLots_AddGridPasses(FRDGBuilder& GraphBuilder, FRDGBufferRef Source, uint32 First, uint32 Entries, float Grow, double Span, bool bProject)
{
	FCSCityLots_StreetGrid Out;
	const float InvCell = float(1.0 / LotsGridCellCm);
	const FRDGBufferSRVRef DerivedIn = GraphBuilder.CreateSRV(Source);
	const FRDGBufferRef Counts = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLots_Buckets), TEXT("CSCityLots.StreetCounts"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
	if (Entries > 0)
	{
		FCSCityLotsStreetCountCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsStreetCountCS::FParameters>();
		Params->LotsDerivedIn = DerivedIn;
		Params->LotsStreetFirst = First;
		Params->LotsStreetNumEntries = Entries;
		Params->LotsStreetGrow = Grow;
		Params->LotsInvCell = InvCell;
		Params->LotsStreetCounts = GraphBuilder.CreateUAV(Counts);
		FCSCityLotsStreetCountCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityLotsStreetCountCS::FProjectDim>(bProject);
		TShaderMapRef<FCSCityLotsStreetCountCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.StreetCount (%u%s)", Entries, bProject ? TEXT(", records") : TEXT("")), Shader, Params,
			FComputeShaderUtils::GetGroupCountWrapped(int32(Entries), 64));
	}
	const FRDGBufferRef Offsets = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityLots_Buckets + 1u), TEXT("CSCityLots.StreetOffsets"));
	{
		FCSCityLotsGridScanCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsGridScanCS::FParameters>();
		Params->LotsGridCountsIn = GraphBuilder.CreateSRV(Counts);
		Params->LotsGridOffsetsRW = GraphBuilder.CreateUAV(Offsets);
		TShaderMapRef<FCSCityLotsGridScanCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.StreetScan"), Shader, Params, FIntVector(1, 1, 1));
	}
	const int64 Axis = FMath::FloorToInt64(FMath::Max(Span, 0.0) / LotsGridCellCm) + 2;
	Out.Capacity = uint32(FMath::Clamp<int64>(int64(Entries) * Axis * Axis, 1, MAX_int32 / 4));
	const FRDGBufferRef Items = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Out.Capacity), TEXT("CSCityLots.StreetItems"));
	const uint32 EntryCount = bProject ? 1u : FMath::Max(Entries * CSCityLots_StreetStride, 1u);
	const FRDGBufferRef EntryRows = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), EntryCount), TEXT("CSCityLots.StreetEntries"));
	if (Entries > 0)
	{
		// The counts again, as each bucket's cursor.
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Counts), 0u);
		FCSCityLotsStreetFillCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsStreetFillCS::FParameters>();
		Params->LotsDerivedIn = DerivedIn;
		Params->LotsStreetFirst = First;
		Params->LotsStreetNumEntries = Entries;
		Params->LotsStreetGrow = Grow;
		Params->LotsInvCell = InvCell;
		Params->LotsStreetOffsets = GraphBuilder.CreateSRV(Offsets);
		Params->LotsStreetCursor = GraphBuilder.CreateUAV(Counts);
		Params->LotsStreetItemsRW = GraphBuilder.CreateUAV(Items);
		Params->LotsStreetEntriesRW = GraphBuilder.CreateUAV(EntryRows);
		Params->LotsStreetCapacity = Out.Capacity;
		FCSCityLotsStreetFillCS::FPermutationDomain Permutation;
		Permutation.Set<FCSCityLotsStreetFillCS::FProjectDim>(bProject);
		TShaderMapRef<FCSCityLotsStreetFillCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.StreetFill (%u%s)", Entries, bProject ? TEXT(", records") : TEXT("")), Shader, Params,
			FComputeShaderUtils::GetGroupCountWrapped(int32(Entries), 64));
	}
	else
	{
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Items), 0u);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(EntryRows), 0u);
	}
	Out.Offsets = GraphBuilder.CreateSRV(Offsets);
	Out.Items = GraphBuilder.CreateSRV(Items);
	Out.Entries = GraphBuilder.CreateSRV(EntryRows);
	return Out;
}

// The pieces of rows FirstRow..NumRows - 1 of Derived binned, with room for as many cells as a piece of the widest street plot, its deepest and
// a mitred Gap round it can take each.
FCSCityLots_StreetGrid CSCityLots_AddStreetGridPasses(FRDGBuilder& GraphBuilder, FRDGBufferRef Derived, uint32 FirstRow, uint32 NumRows, const FLotsGpuSettings& Settings)
{
	const uint32 Entries = NumRows > FirstRow ? (NumRows - FirstRow) * uint32(LotPieces) : 0u;
	const double Span = FMath::Max(Settings.Widest, 0.0) + FMath::Max(Settings.Deepest, 0.0) + 8.0 * FMath::Max(Settings.Gap, 0.0);
	return CSCityLots_AddGridPasses(GraphBuilder, Derived, FirstRow * uint32(LotPieces), Entries, float(Settings.Gap), Span, false);
}

// CityEditGpu wave 12 D6a (CSCityLotsGpu.h, Projected): how far an edge is pushed at most (R) and what the obstacles round a plot and the
// records are grown by (R and a Gap): the shader's LotsProject.
FVector4f CSCityLots_ProjectOf(const FLotsGpuSettings& Settings)
{
	const double Reach = FMath::Max(Settings.ProjectReach, 0.0);
	return FVector4f(float(Reach), float(Reach + FMath::Max(Settings.Gap, 0.0)), 0.0f, 0.0f);
}

// A projected derive's stage 1 records (Candidates candidates' LotPieces each) binned for its stage 2: each a piece's stage 1 shape within its
// base plot (an interior plot's diagonal at most), grown by LotsProject.y.
FCSCityLots_StreetGrid CSCityLots_AddRecordGridPasses(FRDGBuilder& GraphBuilder, FRDGBufferRef Records, uint32 Candidates, const FLotsGpuSettings& Settings)
{
	const float Grow = CSCityLots_ProjectOf(Settings).Y;
	const double Span = FMath::Max(Settings.InteriorDiagonal, 0.0) + 2.0 * double(Grow);
	return CSCityLots_AddGridPasses(GraphBuilder, Records, 0u, Candidates * uint32(LotPieces), Grow, Span, true);
}

// CityEditGpu wave 12 D6a: a projected derive's pass (CSCityLotsGpu.h, Projected): its stage, 1 writing Records (cleared first: a
// candidate's place in its list x LotPieces + a piece, CSCityLots_ProjectStride rows each), 2 reading them (binned in its Street grid).
struct FCSCityLots_ProjectPass
{
	uint32 Stage = 0;
	FRDGBufferRef Records = nullptr;
};

// The derive pass over the rows Lots, or GpuList's (LotsDeriveCS): Mode as LotsBaseMode, Out the list read back (with Mode 2 none is written:
// a stand-in), the pieces of Lots from its OutBase'th place on. Street: the street layer's pieces that cut the interior layer's rows (none: a
// pass of street rows). CityEditGpu P8: the roads are Map's (the live map, or R0's copy of it; null: none). CityEditGpu wave 12 D6a: Project,
// a projected derive's stage (In.bProject, decoupled only; its Street the records' grid).
void CSCityLots_AddDerivePass(FRDGBuilder& GraphBuilder, const CSRoad::FRoadMapGpuData* Map, FRDGBufferRef Base,
	FRDGBufferRef Aux, FRDGBufferRef Derived, FRDGBufferRef Out, const TArray<uint32>& Lots, uint32 Mode, const FCSCityLots_Obstacles& In, const FCSCityLots_GpuList* GpuList = nullptr,
	const FCSCityLots_StreetGrid* Street = nullptr, uint32 OutBase = 0, const FCSCityLots_ProjectPass* Project = nullptr)
{
	const int32 Count = GpuList ? int32(GpuList->Capacity) : Lots.Num();
	if (Count == 0) return;
	const FCSCityLots_Shape Shape = CSCityLots_ShapeOf(In.Frame, In.Settings);
	if (!Out) Out = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), LotPieces * CSCityLots_PieceStride), TEXT("CSCityLots.NoOut"));
	FCSCityLotsDeriveCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsDeriveCS::FParameters>();
	Params->LotsInvCell = float(1.0 / LotsGridCellCm);
	Params->LotsBase = GraphBuilder.CreateSRV(Base);
	Params->LotsAux = GraphBuilder.CreateUAV(Aux);
	Params->LotsDerived = GraphBuilder.CreateUAV(Derived);
	Params->LotsOut = GraphBuilder.CreateUAV(Out);
	Params->LotsCandidates = GpuList ? GpuList->Rows : CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Lots, TEXT("CSCityLots.Candidates"), false, true).SRV;
	Params->LotsNumCandidates = uint32(Count);
	Params->LotsCountIn = GpuList ? GraphBuilder.CreateSRV(GpuList->Counts) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoCount"));
	Params->LotsCountAt = GpuList ? GpuList->CountAt + 1u : 0u;
	const int32 GroupsX = FMath::Min(Count, 65535);
	Params->LotsGroupsX = uint32(GroupsX);
	Params->LotsBaseMode = Mode;
	// CityLotEdit: the manual buildings' rows after those the CPU packed (a pass of their own turns the field's table into them).
	uint32 NumReserved = uint32(In.NumReserved);
	Params->LotsReserved = GraphBuilder.CreateSRV(ManualReservedBuffer(GraphBuilder, In.Reserved, NumReserved, In.Manual.Get(), In.Frame.Origin, In.Settings.Gap * 0.5,
		TEXT("CSCityLots.Reserved")));
	Params->LotsNumReserved = NumReserved;
	Params->LotsPaths = In.NumPaths > 0 ? CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, In.Paths, TEXT("CSCityLots.Paths"), false, true).SRV : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoPaths"));
	Params->LotsNumPaths = uint32(In.NumPaths);
	const FTerraceBinding Bound = BindTerraces(GraphBuilder, In.Terraces.Get());
	Params->LotsTerraceTable = Bound.Table;
	Params->LotsTerracePool = Bound.Pool;
	Params->LotsTerracePages = Bound.Pages;
	Params->LotsTerraceOn = In.Terraces ? 1u : 0u;
	Params->LotsTerraceStep = float(In.TerraceStep);
	Params->LotsOriginTerraceCell = Shape.OriginTerraceCell;
	Params->LotsTileFrame = Shape.TileFrame;
	Params->LotsTileOrigin = Shape.TileOrigin;
	Params->LotsSizes = Shape.Sizes;
	Params->LotsSizes2 = Shape.Sizes2;
	const FBuildingMapsBinding Maps = BindBuildingMaps(GraphBuilder, In.BuildingMaps.Get());
	Params->LotsBuildingTable = Maps.Table;
	Params->LotsBuildingCells = Maps.Cells;
	Params->LotsBuildingBox = Maps.Box;
	Params->LotsBuildingOn = Maps.On;
	Params->LotsBuildingOriginCell = FIntPoint(FMath::RoundToInt32(In.Frame.Origin.X / 400.0), FMath::RoundToInt32(In.Frame.Origin.Y / 400.0));
	Params->LotsStoreyHeight = float(In.StoreyHeight);
	Params->LotsInterior = Shape.Interior;
	Params->LotsStreetOffsets = Street ? Street->Offsets : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoStreetOffsets"));
	Params->LotsStreetItems = Street ? Street->Items : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoStreetItems"));
	Params->LotsStreetEntries = Street ? Street->Entries : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoStreetEntries"));
	Params->LotsStreetCapacity = Street ? Street->Capacity : 1u;
	Params->LotsStreetOn = Street ? 1u : 0u;
	Params->LotsOutBase = OutBase;
	// CityEditGpu P8: the map bound by every pass anew (RDG clears what two passes share); unbound (RoadMapOn 0) with no map, or none in it.
	CSRoad::SetRoadMapParameters(GraphBuilder, Map, In.Frame.Origin, Params->RoadMap);
	const TArray<FVector4f>& Clearance = In.Roads.Clearance;
	Params->LotsClearance = Clearance.Num() > 0 ? CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Clearance, TEXT("CSCityLots.Clearance"), false, true).SRV : CSCityLots_NoClearance(GraphBuilder);
	Params->LotsNumClearance = uint32(Clearance.Num());
	Params->LotsRoadReachMax = In.Roads.ReachMax;
	// CityEditGpu wave 12 D1: seated (a pass of Mode 2 writes no piece: never), the ground the pieces are seated on, a zero map in place of the
	// terrain's where there is none. The LOTS_SEAT 0 permutation binds none of it.
	const bool bSeat = In.bSeat && Mode != 2u;
	if (bSeat)
	{
		const FLotsGroundPlace& Ground = In.SeatGround;
		Params->LotsSeatTerrain = Ground.Terrain ? 1u : 0u;
		Params->LayoutTerrainPlayable = CSRoad::GpuTerrainMap(GraphBuilder, Ground.Terrain, 0);
		Params->LayoutTerrainWorld = CSRoad::GpuTerrainMap(GraphBuilder, Ground.Terrain, 1);
		Params->LayoutTerrainPlayableOffsetSize = Ground.PlayableOffsetSize;
		Params->LayoutTerrainWorldOffsetSize = Ground.WorldOffsetSize;
		Params->LayoutTerrainDims = Ground.TerrainDims;
		Params->LayoutTerrainHeightScaleOffset = Ground.HeightScaleOffset;
		Params->LayoutToUnity = Ground.ToUnity;
		Params->LayoutToUnity2 = Ground.ToUnity2;
		Params->LayoutWorldZ = Ground.WorldZ;
	}
	// CityEditGpu wave 12 D2: decoupled (seated only), the street rows hidden; a stand-in of one where there are none.
	const bool bDecoupled = bSeat && In.bDecoupled;
	if (bDecoupled)
	{
		Params->LotsHidden = In.Hidden.Num() > 0 ? CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, In.Hidden, TEXT("CSCityLots.Hidden"), false, true).SRV
			: CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoHidden"));
		Params->LotsNumHidden = uint32(In.Hidden.Num());
	}
	// CityEditGpu wave 12 D6a: projected (decoupled only), the stage's records bound its way and a stand-in the other; a road's boxes reach out
	// to its setback lines (LotsGatherMapRoads: half its setback past its reach), so the map is looked at as far round as the most of both.
	const bool bProject = bDecoupled && In.bProject && Project && Project->Records;
	if (bProject)
	{
		const bool bWrite = Project->Stage == 1u;
		Params->LotsProjectStage = Project->Stage;
		Params->LotsProjectRW = GraphBuilder.CreateUAV(bWrite ? Project->Records
			: GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), 1u), TEXT("CSCityLots.NoRecords")));
		Params->LotsProjectIn = bWrite ? CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoRecordsIn")) : GraphBuilder.CreateSRV(Project->Records);
		Params->LotsProject = CSCityLots_ProjectOf(In.Settings);
		Params->LotsProject.Z = In.bPaintedOnly ? 1.0f : 0.0f;
		float ReachMax = In.Roads.ReachMax;
		for (const FVector4f& One : Clearance) if (One.W == 0.0f) ReachMax = FMath::Max(ReachMax, One.X + One.Y);
		Params->LotsRoadReachMax = ReachMax;
	}
	// CityBitmapLayout_Plan.md step 1: the drawn shapes (a pass of Mode 2 writes no piece: none), a stand-in where there are none.
	const bool bCells = In.Cells && In.CellsWords > 0u && Mode != 2u;
	Params->LotsCellsRW = GraphBuilder.CreateUAV(bCells ? In.Cells : GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 1u), TEXT("CSCityLots.NoCells")));
	Params->LotsCellsOn = bCells ? 1u : 0u;
	Params->LotsCellsWords = bCells ? In.CellsWords : 0u;
	FCSCityLotsDeriveCS::FPermutationDomain Permutation;
	Permutation.Set<FCSCityLotsDeriveCS::FSeatDim>(bSeat);
	Permutation.Set<FCSCityLotsDeriveCS::FDecoupledDim>(bDecoupled);
	Permutation.Set<FCSCityLotsDeriveCS::FProjectDim>(bProject);
	TShaderMapRef<FCSCityLotsDeriveCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel), Permutation);
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.Derive (%d plots, mode %u%s%s%s)", Count, Mode, bSeat ? TEXT(", seated") : TEXT(""),
		bDecoupled ? TEXT(", decoupled") : TEXT(""), !bProject ? TEXT("") : Project->Stage == 1u ? TEXT(", projected stage 1") : TEXT(", projected stage 2")),
		Shader, Params, FIntVector(GroupsX, FMath::DivideAndRoundUp(Count, GroupsX), 1));
}

// A derive on its way: run on the render thread when started, looked at with the city's GPU writes, landed on the game thread.
class FCSCityLots_Derive : public FGpuWrite
{
public:
	TSharedPtr<FLotsGpuData> Data;
	FCSCityLots_Obstacles Obstacles;
	// The rows asked for: the street layer's first (NumStreet of them), then the interior layer's (CityEditGpu wave 9 L8).
	TArray<int32> Lots;
	int32 NumStreet = 0;
	// CityEditGpu wave 12 D6a: projected, the interior rows round them whose records the rows asked for read (stage 1 alone).
	TArray<uint32> Halo;
	bool bBase = false;
	TFunction<void(FLotsDerived&&)> Landed;
	FLotsDerived Result;
	FRHIGPUBufferReadback* Readback = nullptr;
	uint32 OutBytes = 0;

	virtual ~FCSCityLots_Derive() override
	{
		if (!Readback) return;
		ENQUEUE_RENDER_COMMAND(CSCityLotsReadback)([Readback = Readback](FRHICommandListImmediate&) { delete Readback; });
	}

	// CityEditGpu wave 12 D6a (CSCityLotsGpu.h, Projected): with the base pass, the street rows' columns kept first, alone (as a layout's base
	// pass keeps them: they have no pieces); then stage 1 over the rows asked for (Asked, the street layer's, then Interior) and the halo after
	// them, its records binned, and stage 2 over the rows asked for, every piece into the list read back (Out). Stage 2's candidates are stage
	// 1's first ones, at the same places: a piece's own record is the one at its place.
	void AddProjectedPasses(FRDGBuilder& GraphBuilder, const CSRoad::FRoadMapGpuData* Map, FRDGBufferRef Base, FRDGBufferRef Aux, FRDGBufferRef Derived, FRDGBufferRef Out,
		TArray<uint32>&& Asked, const TArray<uint32>& Interior)
	{
		if (bBase && Asked.Num() > 0) CSCityLots_AddDerivePass(GraphBuilder, Map, Base, Aux, Derived, nullptr, Asked, 2u, Obstacles);
		Asked.Append(Interior);
		TArray<uint32> Staged;
		Staged.Reserve(Asked.Num() + Halo.Num());
		Staged.Append(Asked);
		Staged.Append(Halo);
		const uint32 Candidates = uint32(Staged.Num());
		const FRDGBufferRef Records = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Candidates * LotPieces * CSCityLots_ProjectStride),
			TEXT("CSCityLots.ProjectRecords"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Records), 0u);
		FCSCityLots_ProjectPass Stage;
		Stage.Stage = 1u;
		Stage.Records = Records;
		CSCityLots_AddDerivePass(GraphBuilder, Map, Base, Aux, Derived, nullptr, Staged, 0u, Obstacles, nullptr, nullptr, 0u, &Stage);
		const FCSCityLots_StreetGrid Grid = CSCityLots_AddRecordGridPasses(GraphBuilder, Records, Candidates, Obstacles.Settings);
		Stage.Stage = 2u;
		CSCityLots_AddDerivePass(GraphBuilder, Map, Base, Aux, Derived, Out, Asked, 0u, Obstacles, nullptr, &Grid, 0u, &Stage);
	}

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsDerive);
		FLotsGpuData& D = *Data;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLots.Derive"));
		auto Registered = [&GraphBuilder](const TRefCountPtr<FRDGPooledBuffer>& Pooled, const TCHAR* Name) { return Pooled.IsValid() ? GraphBuilder.RegisterExternalBuffer(Pooled, Name) : FRDGBufferRef(nullptr); };
		const FRDGBufferRef Base = Registered(D.Base, TEXT("CSCityLots.Base"));
		const FRDGBufferRef Aux = Registered(D.Aux, TEXT("CSCityLots.Aux"));
		const FRDGBufferRef Derived = Registered(D.Derived, TEXT("CSCityLots.Derived"));
		// CityBitmapLayout_Plan.md step 1: the drawn shapes, which the pieces' cut shapes are written into.
		Obstacles.Cells = Registered(D.Cells, TEXT("CSCityLots.Cells"));
		Obstacles.CellsWords = Obstacles.Cells ? D.CellsWords : 0u;

		// The plots asked for, derived again; their pieces into the current set and the list read back. The street layer's rows first, as ever;
		// then the interior layer's (CityEditGpu wave 9 L8), which the street layer's pieces cut as this derive leaves them (binned between the
		// two), their pieces after the street rows' in the list.
		const int32 Count = Lots.Num();
		if (Count > 0 && Base && Aux && Derived)
		{
			TArray<uint32> Street;
			TArray<uint32> Interior;
			for (int32 I = 0; I < Count; I++) (I < NumStreet ? Street : Interior).Add(uint32(Lots[I]));
			OutBytes = uint32(Count) * LotPieces * CSCityLots_PieceStride * sizeof(FUintVector4);
			FRDGBufferDesc OutDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), uint32(Count) * LotPieces * CSCityLots_PieceStride);
			OutDesc.Usage |= EBufferUsageFlags::SourceCopy;
			const FRDGBufferRef Out = GraphBuilder.CreateBuffer(OutDesc, TEXT("CSCityLots.Out"));
			const uint32 Mode = bBase ? 1u : 0u;
			// CityEditGpu P8: the road map as it now is (this job started once it held the build's roads).
			const CSRoad::FRoadMapGpuData* Map = Obstacles.Roads.Map.Get();
			if (Obstacles.bProject) AddProjectedPasses(GraphBuilder, Map, Base, Aux, Derived, Out, MoveTemp(Street), Interior);
			else
			{
				if (Street.Num() > 0) CSCityLots_AddDerivePass(GraphBuilder, Map, Base, Aux, Derived, Out, Street, Mode, Obstacles);
				if (Interior.Num() > 0)
				{
					const FCSCityLots_StreetGrid Grid = CSCityLots_AddStreetGridPasses(GraphBuilder, Derived, D.InteriorRows, D.NumLots, Obstacles.Settings);
					CSCityLots_AddDerivePass(GraphBuilder, Map, Base, Aux, Derived, Out, Interior, Mode, Obstacles, nullptr, &Grid, uint32(Street.Num()));
				}
			}
			Readback = new FRHIGPUBufferReadback(TEXT("CSCityLots.OutReadback"));
			AddEnqueueCopyPass(GraphBuilder, Readback, Out, OutBytes);
			CSCityLots_NoteReadback(OutBytes);
		}
		GraphBuilder.Execute();
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0) return;
		// Nothing was asked of the GPU (no base yet): it lands with nothing read.
		if (!Readback)
		{
			Result.bRead = false;
			State.store(1, std::memory_order_release);
			return;
		}
		if (!Readback->IsReady()) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLook);
		const int32 Count = Lots.Num();
		Result.Pieces.SetNum(Count);
		if (const uint32* Words = static_cast<const uint32*>(Readback->Lock(OutBytes)))
		{
			const uint32 Stride = CSCityLots_PieceStride * 4u;
			for (int32 C = 0; C < Count; C++)
			{
				for (int32 Piece = 0; Piece < LotPieces; Piece++)
				{
					FLotPiece One;
					if (!CSCityLots_Piece(Words + (uint32(C) * LotPieces + uint32(Piece)) * Stride, Obstacles.Frame.Origin, One)) continue;
					if ((One.Flags & 16u) != 0u) Result.Overflows++;
					if (Obstacles.bProject) CSCityLots_NoteProjected(One);
					Result.Pieces[C].Add(MoveTemp(One));
				}
			}
			Readback->Unlock();
			Result.bRead = true;
		}
		else
		{
			Result.Pieces.Reset();
			Result.bRead = false;
		}
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLand);
		if (Landed) Landed(MoveTemp(Result));
	}
};

namespace
{
// CityEditGpu P8: R0 (FLotsGpuData) from the road map as it is now: the records of its slots in use copied (the map writes them in place), the
// grid it made of them and its nodes held as they are (an update makes a new grid; its slots in use are all the grid lists). No map, or one
// with nothing in it: no R0 (no road).
void CSCityLots_KeepMapR0(FRDGBuilder& GraphBuilder, FLotsGpuData& D, const CSRoad::FRoadMapGpuData* Map)
{
	D.BaseMap.Reset();
	if (!Map || !Map->Roads.IsValid() || !Map->Nodes.IsValid() || !Map->GridOffsets.IsValid() || !Map->GridItems.IsValid() || Map->RoadSlots == 0) return;
	const TSharedRef<CSRoad::FRoadMapGpuData> Kept = MakeShared<CSRoad::FRoadMapGpuData>();
	const uint32 Rows = Map->RoadSlots * CSRoad::RoadMapRoadStride;
	const FRDGBufferRef Copy = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Rows), TEXT("CSCityLots.R0Map"));
	AddCopyBufferPass(GraphBuilder, Copy, 0, GraphBuilder.RegisterExternalBuffer(Map->Roads, TEXT("CSRoadMap.Roads")), 0, uint64(Rows) * sizeof(FVector4f));
	GraphBuilder.QueueBufferExtraction(Copy, &Kept->Roads);
	Kept->Nodes = Map->Nodes;
	Kept->GridOffsets = Map->GridOffsets;
	Kept->GridItems = Map->GridItems;
	Kept->RoadCapacity = Map->RoadSlots;
	Kept->NodeCapacity = Map->NodeCapacity;
	Kept->RoadSlots = Map->RoadSlots;
	Kept->NodeSlots = Map->NodeSlots;
	Kept->GridCapacity = Map->GridCapacity;
	Kept->Origin = Map->Origin;
	Kept->Serial = Map->Serial;
	D.BaseMap = Kept;
}
}

// The base on the GPU being laid out (FLotsGpu::LayOut): the layouts' passes writing the base's rows (CSCityLotsLayoutGpu.h: the interior
// layer's first, then the street layer's; the building maps read; what they read kept), the base pass keeping each street plot's columns (no
// pieces: the derive after it), the road map's records as they are then copied (R0), the rows by tile; each row's base tile read
// back. Or part of it laid out again (FLotsGpu::Reslot): each layer's passes over what was kept (the street layer's from its inputs packed
// afresh, a reslot's), the rows that changed rewritten and listed, the street rows' columns kept again among R0 and the streets' reserved
// plots the street layer was packed with (packed afresh: the roads as they are now, R0 from then on), the rows by tile again; the lists read
// back. Or every street row's columns kept again among R0 and the whole registry read back (FLotsGpu::Relist).
class FCSCityLots_Layout : public FGpuWrite
{
public:
	enum class EMode : uint8 { LayOut, Relayout, Relist };
	EMode Mode = EMode::LayOut;
	TSharedPtr<FLotsGpuData> Data;
	// The street layer's inputs, and the interior layer's (CityEditGpu wave 9 L8; none: no interior rows), whose rows come first.
	TSharedPtr<FLotsLayoutInputs> Inputs;
	TSharedPtr<FLotsLayoutInputs> InteriorInputs;
	TSharedPtr<FBuildingMapsGpu> Maps;
	FCSCityLots_Obstacles Obstacles;
	FIntVector4 Rect = FIntVector4(0, 0, 1, 1);
	// Laying out again: the boxes, room for the rows that change (each layer's).
	FLotsRelayoutPass Pass;
	FLotsRelayoutPass InteriorPass;
	TFunction<void(FLotsLaidOut&&)> Landed;
	FLotsLaidOut Result;
	// What is read back, a part each (0 the street layer's, 1 the interior layer's): a list (the whole registry in part 0, or a layer's rows that
	// changed) and a layout's counts.
	FRHIGPUBufferReadback* ListReadback[2] = { nullptr, nullptr };
	FRHIGPUBufferReadback* StatsReadback[2] = { nullptr, nullptr };
	uint32 ListRows[2] = { 0u, 0u };
	uint32 Rows = 0;
	uint32 InteriorRows = 0;

	virtual ~FCSCityLots_Layout() override
	{
		if (!ListReadback[0] && !ListReadback[1] && !StatsReadback[0] && !StatsReadback[1]) return;
		ENQUEUE_RENDER_COMMAND(CSCityLotsLayoutReadback)([List0 = ListReadback[0], List1 = ListReadback[1], Stats0 = StatsReadback[0], Stats1 = StatsReadback[1]](FRHICommandListImmediate&)
		{
			delete List0;
			delete List1;
			delete Stats0;
			delete Stats1;
		});
	}

	// Part P's list (Count rows of List) read back.
	void ReadList(FRDGBuilder& GraphBuilder, int32 P, FRDGBufferRef List, uint32 Count)
	{
		ListRows[P] = Count;
		ListReadback[P] = new FRHIGPUBufferReadback(TEXT("CSCityLots.LayoutListReadback"));
		AddEnqueueCopyPass(GraphBuilder, ListReadback[P], List, Count * sizeof(FUintVector4));
		CSCityLots_NoteReadback(uint64(Count) * sizeof(FUintVector4));
	}

	// Part P's layout's counts read back.
	void ReadStats(FRDGBuilder& GraphBuilder, int32 P, FRDGBufferRef Stats)
	{
		StatsReadback[P] = new FRHIGPUBufferReadback(TEXT("CSCityLots.LayoutStatsReadback"));
		AddEnqueueCopyPass(GraphBuilder, StatsReadback[P], Stats, uint32(ELotsLayoutStat::Num) * sizeof(uint32));
		CSCityLots_NoteReadback(uint64(ELotsLayoutStat::Num) * sizeof(uint32));
	}

	// The street layer's rows (the base pass keeps their columns: the interior layer's have none, CSCityLots.usf).
	TArray<uint32> StreetRows() const
	{
		TArray<uint32> Out;
		Out.Reserve(int32(Rows - InteriorRows));
		for (uint32 Row = InteriorRows; Row < Rows; Row++) Out.Add(Row);
		return Out;
	}

	void Run(FRHICommandListImmediate& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayOut);
		FLotsGpuData& D = *Data;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLots.LayOut"));
		auto Registered = [&GraphBuilder](const TRefCountPtr<FRDGPooledBuffer>& Pooled, const TCHAR* Name) { return Pooled.IsValid() ? GraphBuilder.RegisterExternalBuffer(Pooled, Name) : FRDGBufferRef(nullptr); };
		// CityEditGpu P8: the road map as it now is (a new base's job started once it held the build's roads).
		const CSRoad::FRoadMapGpuData* Map = Obstacles.Roads.Map.Get();
		InteriorRows = InteriorInputs ? InteriorInputs->NumAddresses : 0u;
		Rows = InteriorRows + Inputs->NumAddresses;
		const uint32 Count = FMath::Max(Rows, 1u);
		if (Mode != EMode::LayOut)
		{
			// Of the base as it is: nothing when it has no rows (nothing read back).
			if (!D.Base.IsValid() || !D.Aux.IsValid() || !D.Derived.IsValid() || !D.Registry.IsValid() || Rows == 0 || D.NumLots != Rows || D.InteriorRows != InteriorRows)
			{
				GraphBuilder.Execute();
				return;
			}
			const FRDGBufferRef Base = Registered(D.Base, TEXT("CSCityLots.Base"));
			const FRDGBufferRef Aux = Registered(D.Aux, TEXT("CSCityLots.Aux"));
			const FRDGBufferRef Derived = Registered(D.Derived, TEXT("CSCityLots.Derived"));
			const FRDGBufferRef Registry = Registered(D.Registry, TEXT("CSCityLotsLayout.Registry"));
			// What the street rows' columns are kept among: R0, or the roads as they are now where the street layer is packed afresh (a reslot,
			// whose sides within reach of what changed since are all laid out among them: R0 from then on).
			const bool bPacked = Mode == EMode::Relayout && Pass.bFreshInputs;
			// CityEditGpu P8: the road map's R0 copy, or the map as it now is.
			const CSRoad::FRoadMapGpuData* KeptMap = bPacked ? Map : D.BaseMap.Get();
			if (Mode == EMode::Relayout)
			{
				// Each layer's rows that changed rewritten in place and listed. The interior layer's keep no columns (CSCityLots.usf); the street
				// layer's are kept among those (a thread group a row of its list, its count its layout's Changed stat).
				FLotsLayoutExtra Part;
				Part.Registry = Registry;
				if (InteriorRows > 0 && InteriorPass.ChangedCapacity > 0 && D.InteriorLayout.Slots.IsValid())
				{
					const FLotsLayoutBuffers Inner = AddLotsLayoutPasses(GraphBuilder, *InteriorInputs, Base, Maps.Get(), &D.InteriorLayout, &InteriorPass, Part);
					ReadList(GraphBuilder, 1, Inner.Changed, InteriorPass.ChangedCapacity);
					ReadStats(GraphBuilder, 1, Inner.Stats);
				}
				Part.RowBase = InteriorRows;
				const FLotsLayoutBuffers Laid = AddLotsLayoutPasses(GraphBuilder, *Inputs, Base, Maps.Get(), &D.Layout, &Pass, Part);
				FCSCityLots_GpuList Changed;
				Changed.Rows = GraphBuilder.CreateSRV(Laid.ChangedRows);
				Changed.Capacity = FMath::Max(Pass.ChangedCapacity, 1u);
				Changed.Counts = Laid.Stats;
				Changed.CountAt = uint32(ELotsLayoutStat::Changed);
				CSCityLots_AddDerivePass(GraphBuilder, KeptMap, Base, Aux, Derived, nullptr, TArray<uint32>(), 2u, Obstacles, &Changed);
				if (bPacked) CSCityLots_KeepMapR0(GraphBuilder, D, Map);
				ReadList(GraphBuilder, 0, Laid.Changed, Changed.Capacity);
				ReadStats(GraphBuilder, 0, Laid.Stats);
			}
			else
			{
				// Every street row's columns kept again among R0; the registry as the relayouts left it.
				if (Rows > InteriorRows) CSCityLots_AddDerivePass(GraphBuilder, KeptMap, Base, Aux, Derived, nullptr, StreetRows(), 2u, Obstacles);
				ReadList(GraphBuilder, 0, Registry, Rows);
			}
			const FLotsOrderBuffers Ordered = AddLotsOrderPasses(GraphBuilder, Registry, Rows, D.IndexRect);
			GraphBuilder.QueueBufferExtraction(Ordered.Order, &D.Order);
			GraphBuilder.QueueBufferExtraction(Ordered.TileIndex, &D.TileIndex);
			GraphBuilder.Execute();
			return;
		}

		// The rows: the candidates' addresses (the interior layer's first), each its plot's or none, and each one's registry; their columns, their
		// pieces (none yet). What the layouts read is kept. The layouts write every row they have: with none, the one row of each is none.
		FRDGBufferDesc BaseDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * CSCityLots_BaseStride);
		BaseDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Base = GraphBuilder.CreateBuffer(BaseDesc, TEXT("CSCityLots.Base"));
		FRDGBufferDesc RegistryDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count);
		RegistryDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Registry = GraphBuilder.CreateBuffer(RegistryDesc, TEXT("CSCityLotsLayout.Registry"));
		if (Rows == 0)
		{
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Base), 0u);
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Registry), 0u);
		}
		D.Layout = FLotsLayoutResident();
		D.InteriorLayout = FLotsLayoutResident();
		FLotsLayoutExtra Part;
		Part.Registry = Registry;
		if (InteriorRows > 0)
		{
			const FLotsLayoutBuffers Inner = AddLotsLayoutPasses(GraphBuilder, *InteriorInputs, Base, Maps.Get(), &D.InteriorLayout, nullptr, Part);
			ReadStats(GraphBuilder, 1, Inner.Stats);
		}
		Part.RowBase = InteriorRows;
		const FLotsLayoutBuffers Laid = AddLotsLayoutPasses(GraphBuilder, *Inputs, Base, Maps.Get(), &D.Layout, nullptr, Part);
		const FRDGBufferRef Aux = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * CSCityLots_AuxStride), TEXT("CSCityLots.Aux"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Aux), 0u);
		const FRDGBufferRef Derived = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Count * LotPieces * CSCityLots_PieceStride), TEXT("CSCityLots.Derived"));
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Derived), 0u);
		if (Rows > InteriorRows) CSCityLots_AddDerivePass(GraphBuilder, Map, Base, Aux, Derived, nullptr, StreetRows(), 2u, Obstacles);
		// R0: the road map's records and grid as they are now, what the rows laid out again later keep their columns among.
		CSCityLots_KeepMapR0(GraphBuilder, D, Map);
		const FLotsOrderBuffers Ordered = AddLotsOrderPasses(GraphBuilder, Registry, Rows, Rect);
		GraphBuilder.QueueBufferExtraction(Base, &D.Base);
		GraphBuilder.QueueBufferExtraction(Aux, &D.Aux);
		GraphBuilder.QueueBufferExtraction(Derived, &D.Derived);
		GraphBuilder.QueueBufferExtraction(Registry, &D.Registry);
		GraphBuilder.QueueBufferExtraction(Ordered.Order, &D.Order);
		GraphBuilder.QueueBufferExtraction(Ordered.TileIndex, &D.TileIndex);
		D.NumLots = Rows;
		D.InteriorRows = InteriorRows;
		D.IndexRect = LotsIndexRectOf(Rect);
		ReadList(GraphBuilder, 0, Registry, Count);
		ReadStats(GraphBuilder, 0, Laid.Stats);
		GraphBuilder.Execute();
	}

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0) return;
		// Nothing was asked of the GPU: it lands with nothing read.
		if (!ListReadback[0])
		{
			Result.bRead = false;
			State.store(1, std::memory_order_release);
			return;
		}
		for (int32 P = 0; P < 2; P++) if ((ListReadback[P] && !ListReadback[P]->IsReady()) || (StatsReadback[P] && !StatsReadback[P]->IsReady())) return;
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayoutLook);
		// Each layout's counts (a part's own say how many of its list are there), and their sum (FLotsLayoutStats::Add: a most the most).
		FLotsLayoutStats Parts[2];
		for (int32 P = 0; P < 2; P++)
		{
			if (!StatsReadback[P]) continue;
			if (const uint32* Counts = static_cast<const uint32*>(StatsReadback[P]->Lock(uint32(ELotsLayoutStat::Num) * sizeof(uint32))))
			{
				for (int32 I = 0; I < int32(ELotsLayoutStat::Num); I++) Parts[P].Counts[I] = Counts[I];
				StatsReadback[P]->Unlock();
			}
			Result.Stats.Add(Parts[P]);
		}
		if (Mode == EMode::LayOut)
		{
			if (Inputs) Result.Stats.Counts[uint8(ELotsLayoutStat::Cut)] += Inputs->Cut;
			if (InteriorInputs) Result.Stats.Counts[uint8(ELotsLayoutStat::Cut)] += InteriorInputs->Cut;
		}
		Result.bPartial = Mode == EMode::Relayout;
		bool bRead = true;
		for (int32 P = 0; P < 2; P++)
		{
			if (!ListReadback[P]) continue;
			const FUintVector4* List = static_cast<const FUintVector4*>(ListReadback[P]->Lock(ListRows[P] * sizeof(FUintVector4)));
			if (!List)
			{
				bRead = false;
				continue;
			}
			if (Result.bPartial)
			{
				// The rows that changed: (row, has a plot, its base tile), in no order.
				const uint32 Changed = Parts[P].Get(ELotsLayoutStat::Changed);
				Result.bOverflow = Result.bOverflow || Changed > ListRows[P];
				for (uint32 I = 0; I < FMath::Min(Changed, ListRows[P]); I++)
				{
					const FUintVector4& Entry = List[I];
					if (Entry.Y != 0u) Result.Rows.Add(TPair<int32, FIntPoint>(int32(Entry.X), FIntPoint(int32(Entry.Z), int32(Entry.W))));
					else Result.Gone.Add(int32(Entry.X));
				}
			}
			else for (uint32 Row = 0; Row < Rows; Row++) if (List[Row].X != 0u) Result.Rows.Add(TPair<int32, FIntPoint>(int32(Row), FIntPoint(int32(List[Row].Y), int32(List[Row].Z))));
			ListReadback[P]->Unlock();
		}
		Result.bRead = bRead;
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayoutLand);
		if (Landed) Landed(MoveTemp(Result));
	}
};
}

FLotsGpu::FLotsGpu(const FLotsTileFrame& InFrame, const FLotsGpuSettings& InSettings)
	: Frame(InFrame), Settings(InSettings), Data(MakeShared<FLotsGpuData>()), InFlight(MakeShared<FFacadeGpu>()), Serial(++LastSerial)
{
	if (Frame.Radius > LotsMaxRadius) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity lots: pieces can land %d tiles from their base tile, the tiles' fingerprints look %d round (LotsMaxRadius)"), Frame.Radius, LotsMaxRadius);
}

FLotsGpu::~FLotsGpu() = default;

void FLotsGpu::LayOut(const TSharedRef<FLotsLayoutInputs>& Inputs, const TSharedPtr<FLotsLayoutInputs>& Interior, const FIntRect& TileRect, const TSharedPtr<FBuildingMapsGpu>& Maps,
	TFunction<void(FLotsLaidOut&&)> Landed, TFunction<void()>* OutStart)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsLayOut);
	CurrentWrites++;
	// The interior layer's rows first (none without one, or with no piece in it).
	InteriorInputs.Reset();
	if (Interior.IsValid() && Interior->NumAddresses > 0) InteriorInputs = Interior;
	InteriorRows = InteriorInputs ? int32(InteriorInputs->NumAddresses) : 0;
	Rows = InteriorRows + int32(Inputs->NumAddresses);
	NumLots = 0;
	ByTile.Reset();
	RowTiles.Init(FIntPoint(MIN_int32, MIN_int32), Rows);
	BaseBounds = FBox2D(ForceInit);
	bLanded = false;
	LayoutInputs = Inputs;
	const FIntVector4 Asked(TileRect.Min.X, TileRect.Min.Y, TileRect.Max.X - TileRect.Min.X + 1, TileRect.Max.Y - TileRect.Min.Y + 1);
	IndexRect = LotsIndexRectOf(Asked);
	if (IndexRect.Z < Asked.Z || IndexRect.W < Asked.W)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity lots: the base's %d x %d tiles listed as %d x %d (LotsMaxIndexSide): the rows past them by the edge's tiles"), Asked.Z, Asked.W,
			IndexRect.Z, IndexRect.W);
	}
	// The reserved plots as the base pass keeps the columns among them, then and whenever part of it is laid out again (till a reslot packs the
	// street layer afresh); nothing changed since.
	BaseReserved = ReservedRows;
	NumBaseReserved = NumReserved;
	ChangedSincePack.Reset();
	const TSharedRef<FCSCityLots_Layout> Job = MakeShared<FCSCityLots_Layout>();
	Job->Gpu = InFlight;
	Job->Data = Data;
	Job->Inputs = Inputs;
	Job->InteriorInputs = InteriorInputs;
	Job->Maps = Maps;
	// The base pass keeps each plot's columns among the roads and the streets' reserved plots, as the derives after it take them.
	Job->Obstacles.Reserved = BaseReserved;
	Job->Obstacles.NumReserved = NumBaseReserved;
	Job->Obstacles.Frame = Frame;
	Job->Obstacles.Settings = Settings;
	Job->Obstacles.Roads = RoadSource;
	Job->Rect = IndexRect;
	Job->Result.BaseSerial = Serial;
	Job->Landed = MoveTemp(Landed);
	// CityEditGpu P8: started now, or handed back for the caller to start (its base pass and R0 read the road map as it is then).
	TFunction<void()> Start = [Job]()
	{
		ENQUEUE_RENDER_COMMAND(CSCityLotsLayOut)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
		AddGpuWrite(Job);
	};
	if (OutStart) *OutStart = MoveTemp(Start);
	else Start();
}

namespace
{
// The most rows of one layout's a relayout over WorldBoxes can change. A side a box reaches (within a side reach of its anchor's box) has its
// candidates made again; one of another anchor changes only when one of those is in its way or it in theirs: its anchor's box within two
// candidates' reach and a Gap of the first's, each candidate within a side reach of its anchor's box. Each anchor's room is its own, or the
// interior layer's (the same for every piece). CityEditGpu wave 12 D3, the facing layer: its tiles that give way again (FacingRelayoutTiles),
// every address of theirs.
int64 CSCityLots_RelayoutBound(const FLotsLayoutInputs& In, TConstArrayView<FBox2D> WorldBoxes)
{
	if (const FFacingInteriorLayout* Facing = In.Interior ? In.Interior->Facing.Get() : nullptr)
	{
		TArray<uint32> Tiles;
		uint32 Traced = 0;
		uint32 Resolved = 0;
		FacingRelayoutTiles(*Facing, WorldBoxes, Tiles, Traced, Resolved);
		return Traced > 0u ? int64(Resolved) * int64(Facing->PerTile) * int64(In.Interior->Room) : 0;
	}
	const double Grow = 3.0 * double(In.SideReach);
	int64 Bound = 0;
	for (int32 Anchor = 0; Anchor < In.AnchorBoxes.Num(); Anchor++)
	{
		uint32 Room = 0;
		if (In.Interior) Room = In.Interior->Room;
		else if (Anchor * 4 + 3 < In.Anchors.Num()) Room = In.Anchors[Anchor * 4 + 3].W;
		else break;
		if (!In.AnchorBoxes[Anchor].bIsValid) continue;
		const FBox2D Reach = In.AnchorBoxes[Anchor].ExpandBy(Grow);
		for (const FBox2D& Box : WorldBoxes)
		{
			if (!Box.bIsValid || !Reach.Intersect(FBox2D(Box.Min - In.Origin, Box.Max - In.Origin))) continue;
			Bound += 2 * int64(Room);
			break;
		}
	}
	return Bound;
}
}

int32 FLotsGpu::RelayoutBound(TConstArrayView<FBox2D> WorldBoxes) const
{
	if (!LayoutInputs || Rows == 0) return 0;
	int64 Bound = CSCityLots_RelayoutBound(*LayoutInputs, WorldBoxes);
	if (InteriorInputs) Bound += CSCityLots_RelayoutBound(*InteriorInputs, WorldBoxes);
	return int32(FMath::Min<int64>(Bound, Rows));
}

int32 FLotsGpu::NumStreetAnchors() const
{
	int32 Count = 0;
	for (const TPair<uint64, TArray<FStreetAnchor>>& Pair : StreetAnchors) Count += Pair.Value.Num();
	return Count;
}

void FLotsGpu::SetStreetTable(TConstArrayView<uint64> Keys, TConstArrayView<FRoadLine> Lines, TConstArrayView<FLotsAnchorPlace> Places, uint32 PackedAddresses,
	const FLotSettings& LotSettings, double Vacancy, const FLotsLayoutPlace& Place, double SlotRoom, double SizeCap)
{
	StreetAnchors.Reset();
	FreeStreetRows.Reset();
	FreeStreetAddresses.Reset();
	EmptiedStreet.Reset();
	NumStreetRows = 0;
	for (int32 I = 0; I < FMath::Min3(Keys.Num(), Lines.Num(), Places.Num()); I++)
	{
		FStreetAnchor& One = StreetAnchors.FindOrAdd(Keys[I]).AddDefaulted_GetRef();
		One.Line = Lines[I];
		One.Place = Places[I];
		One.Place.bReslot = false;
		if (One.Place.Row != INDEX_NONE) NumStreetRows = FMath::Max(NumStreetRows, One.Place.Row + 1);
	}
	StreetAddressHigh = PackedAddresses;
	StreetRoom = LayoutInputs ? LayoutInputs->NumAddresses : PackedAddresses;
	StreetSettings = LotSettings;
	StreetVacancy = Vacancy;
	StreetPlace = Place;
	StreetSlotRoom = SlotRoom;
	StreetSizeCap = SizeCap;
}

namespace
{
// Count addresses from the free ranges (the first one with room; what is left of it stays free), else past High within Room. False: none.
bool CSCityLots_TakeAddresses(TArray<FUintVector2>& Free, uint32& High, uint32 Room, uint32 Count, uint32& OutFirst)
{
	for (int32 I = 0; I < Free.Num(); I++)
	{
		if (Free[I].Y < Count) continue;
		OutFirst = Free[I].X;
		Free[I].X += Count;
		Free[I].Y -= Count;
		if (Free[I].Y == 0u) Free.RemoveAtSwap(I);
		return true;
	}
	if (uint64(High) + Count > uint64(Room)) return false;
	OutFirst = High;
	High += Count;
	return true;
}

// The free ranges in order, those that touch as one.
void CSCityLots_MergeAddresses(TArray<FUintVector2>& Free)
{
	Free.Sort([](const FUintVector2& A, const FUintVector2& B) { return A.X < B.X; });
	TArray<FUintVector2> Merged;
	for (const FUintVector2& Range : Free)
	{
		if (Range.Y == 0u) continue;
		if (Merged.Num() > 0 && Merged.Last().X + Merged.Last().Y == Range.X) Merged.Last().Y += Range.Y;
		else Merged.Add(Range);
	}
	Free = MoveTemp(Merged);
}
}

bool FLotsGpu::Reslot(TConstArrayView<uint64> CameKeys, TConstArrayView<FRoadLine> CameLines, TConstArrayView<uint64> Gone, const TArray<FRoadLine>* Roads, const TArray<FPolygon>* Reserved,
	TConstArrayView<FBox2D> WorldBoxes, const TSharedPtr<FBuildingMapsGpu>& Maps, TFunction<void(FLotsLaidOut&&)> Landed, bool& bNoRoom)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsReslot);
	CurrentWrites++;
	bNoRoom = false;
	if (!bLanded || !LayoutInputs || Rows == 0) return false;
	const bool bAnchors = CameKeys.Num() > 0 || Gone.Num() > 0;
	const bool bPack = Roads && Reserved;
	if (bAnchors && !bPack) return false;
	// The boxes, as one round them all past the most a pass takes; relative to the origin.
	TArray<FBox2D> Used;
	FBox2D All(ForceInit);
	for (const FBox2D& Box : WorldBoxes)
	{
		if (!Box.bIsValid) continue;
		All += Box;
		Used.Add(Box);
	}
	if (Used.Num() > 64) Used = { All };
	if (!bAnchors && !bPack && Used.Num() == 0) return false;
	// The rows the last reslot emptied are free now (that pass ran before this one does).
	for (const FLotsAnchorPlace& Was : EmptiedStreet)
	{
		FreeStreetRows.Add(Was.Row);
		if (Was.Room > 0u) FreeStreetAddresses.Add(FUintVector2(Was.First, 2u * Was.Room));
	}
	EmptiedStreet.Reset();
	CSCityLots_MergeAddresses(FreeStreetAddresses);
	// Room for what came, or nothing changes.
	TArray<int32> Rooms;
	Rooms.SetNumZeroed(CameLines.Num());
	{
		TArray<FUintVector2> Free = FreeStreetAddresses;
		uint32 High = StreetAddressHigh;
		for (int32 I = 0; I < CameLines.Num(); I++)
		{
			Rooms[I] = LotsAnchorRoom(CameLines[I], StreetSettings, StreetSlotRoom);
			uint32 First = 0;
			if (Rooms[I] > 0 && !CSCityLots_TakeAddresses(Free, High, StreetRoom, 2u * uint32(Rooms[I]), First))
			{
				bNoRoom = true;
				return false;
			}
		}
	}
	// What went: its rows emptied in this pass (laid out again: their plots go), free from the next. What came: rows and addresses of its own.
	const uint32 PassSerial = bAnchors ? (ReslotSerial = ReslotSerial % 0xFFFFFFu + 1u) : 0u;
	TArray<FLotsAnchorPlace> Emptied;
	TArray<FBox2D> Moved;
	auto LineBox = [](const FRoadLine& Line)
	{
		FBox2D Box(ForceInit);
		for (const FVector& Point : Line.Points) Box += FVector2D(Point);
		return Box;
	};
	for (const uint64 Key : Gone)
	{
		TArray<FStreetAnchor> Was;
		if (!StreetAnchors.RemoveAndCopyValue(Key, Was)) continue;
		for (FStreetAnchor& One : Was)
		{
			if (One.Place.Row == INDEX_NONE) continue;
			One.Place.bReslot = true;
			Emptied.Add(One.Place);
			Moved.Add(LineBox(One.Line));
		}
	}
	for (TPair<uint64, TArray<FStreetAnchor>>& Pair : StreetAnchors) for (FStreetAnchor& One : Pair.Value) One.Place.bReslot = false;
	for (int32 I = 0; I < CameLines.Num(); I++)
	{
		FStreetAnchor& One = StreetAnchors.FindOrAdd(CameKeys[I]).AddDefaulted_GetRef();
		One.Line = CameLines[I];
		One.Place = FLotsAnchorPlace();
		if (Rooms[I] <= 0) continue;
		One.Place.Row = FreeStreetRows.Num() > 0 ? FreeStreetRows.Pop(EAllowShrinking::No) : NumStreetRows++;
		One.Place.Room = uint32(Rooms[I]);
		CSCityLots_TakeAddresses(FreeStreetAddresses, StreetAddressHigh, StreetRoom, 2u * One.Place.Room, One.Place.First);
		One.Place.bReslot = true;
		Moved.Add(LineBox(One.Line));
	}
	// The street layer packed afresh: each row as the table has it (a row emptied now laid out again with no anchor, a free one with no room).
	TSharedPtr<FLotsLayoutInputs> Inputs = LayoutInputs;
	if (bPack)
	{
		TArray<const FRoadLine*> RowLines;
		TArray<FLotsAnchorPlace> RowPlaces;
		RowLines.Init(nullptr, NumStreetRows);
		RowPlaces.SetNum(NumStreetRows);
		for (int32 Row = 0; Row < NumStreetRows; Row++) RowPlaces[Row].Row = Row;
		for (const FLotsAnchorPlace& Was : Emptied) if (RowPlaces.IsValidIndex(Was.Row)) RowPlaces[Was.Row] = Was;
		for (const TPair<uint64, TArray<FStreetAnchor>>& Pair : StreetAnchors)
		{
			for (const FStreetAnchor& One : Pair.Value)
			{
				if (!RowPlaces.IsValidIndex(One.Place.Row)) continue;
				RowLines[One.Place.Row] = &One.Line;
				RowPlaces[One.Place.Row] = One.Place;
			}
		}
		const TSharedRef<FLotsLayoutInputs> Packed = PackLotsLayoutAt(RowLines, RowPlaces, StreetRoom, PassSerial, *Roads, *Reserved, StreetSettings, StreetVacancy, StreetPlace,
			LayoutInputs->Origin, StreetSlotRoom, StreetSizeCap);
		Packed->TileFrame = LayoutInputs->TileFrame;
		Packed->TileOrigin = LayoutInputs->TileOrigin;
		// CityEditGpu wave 11 L: its ids made as the base's were (the network's: from the slots' middles), its depth floor the base's.
		Packed->bCentreIds = LayoutInputs->bCentreIds;
		Packed->DepthFloor = LayoutInputs->DepthFloor;
		Inputs = Packed;
	}
	// The sides laid out again: those the boxes reach (the maps changed there) and, packed afresh, every side within reach of what changed since
	// the street layer was last packed (the roads and streets' reserved plots that came or went, the anchors that came and went): those laid out
	// among the roads as they are now, every row that can change with them is (its columns are kept among them, R0 from now on). Relative to
	// the origin; past 64, the box round them all.
	TArray<FBox2D> Touched = Used;
	if (bPack)
	{
		Touched.Append(ChangedSincePack);
		Touched.Append(Moved);
	}
	if (Touched.Num() > 64)
	{
		FBox2D Round(ForceInit);
		for (const FBox2D& Box : Touched) Round += Box;
		Touched = { Round };
	}
	auto Relative = [this](TConstArrayView<FBox2D> In)
	{
		TArray<FVector4f> Out;
		for (const FBox2D& Box : In) Out.Add(FVector4f(float(Box.Min.X - Frame.Origin.X), float(Box.Min.Y - Frame.Origin.Y), float(Box.Max.X - Frame.Origin.X), float(Box.Max.Y - Frame.Origin.Y)));
		return Out;
	};
	// The reserved plots the street layer is packed with: those of the last pack, or the streets' as they are now.
	if (bPack)
	{
		BaseReserved = ReservedRows;
		NumBaseReserved = NumReserved;
		ChangedSincePack.Reset();
	}
	const TSharedRef<FCSCityLots_Layout> Job = MakeShared<FCSCityLots_Layout>();
	Job->Mode = FCSCityLots_Layout::EMode::Relayout;
	Job->Gpu = InFlight;
	Job->Data = Data;
	Job->Inputs = Inputs;
	Job->InteriorInputs = InteriorInputs;
	Job->Maps = Maps;
	Job->Obstacles.Reserved = BaseReserved;
	Job->Obstacles.NumReserved = NumBaseReserved;
	Job->Obstacles.Frame = Frame;
	Job->Obstacles.Settings = Settings;
	Job->Obstacles.Roads = RoadSource;
	// Each layer's own room for the rows it changes: the street layer's, those of the sides laid out again and of every anchor whose plots can
	// give way to theirs or they to them, and the rows the anchors that went emptied; the interior layer's those the maps' boxes reach (it reads
	// no road; none: not laid out again). CityEditGpu wave 12 D3, the facing layer: its tiles the boxes reach traced again (a serial of their
	// own), those round them giving way again (FacingRelayoutTiles); none reached, none.
	if (InteriorInputs && Used.Num() > 0)
	{
		Job->InteriorPass.Boxes = Relative(Used);
		if (const FFacingInteriorLayout* Facing = InteriorInputs->Interior ? InteriorInputs->Interior->Facing.Get() : nullptr)
		{
			FLotsRelayoutPass& Inner = Job->InteriorPass;
			FacingRelayoutTiles(*Facing, Used, Inner.FacingTiles, Inner.FacingTraced, Inner.FacingResolved);
			const int64 Resolved = int64(Inner.FacingResolved) * int64(Facing->PerTile) * int64(InteriorInputs->Interior->Room);
			Inner.ChangedCapacity = Inner.FacingTraced > 0u ? uint32(FMath::Min<int64>(Resolved, InteriorRows)) : 0u;
			if (Inner.FacingTraced > 0u) Inner.Serial = InteriorReslotSerial = InteriorReslotSerial % 0xFFFFFFu + 1u;
		}
		else Job->InteriorPass.ChangedCapacity = uint32(FMath::Min<int64>(CSCityLots_RelayoutBound(*InteriorInputs, Used), InteriorRows));
	}
	int64 Bound = CSCityLots_RelayoutBound(*Inputs, Touched);
	for (const FLotsAnchorPlace& Was : Emptied) Bound += 2 * int64(Was.Room);
	Job->Pass.Boxes = Relative(Touched);
	Job->Pass.ChangedCapacity = uint32(FMath::Clamp<int64>(Bound, 1, FMath::Max(Rows - InteriorRows, 1)));
	if (const int32 Cap = CVarCSCityLotsRelayoutListCap.GetValueOnAnyThread(); Cap > 0)
	{
		Job->Pass.ChangedCapacity = FMath::Min(Job->Pass.ChangedCapacity, uint32(Cap));
		if (Job->InteriorPass.ChangedCapacity > 0u) Job->InteriorPass.ChangedCapacity = FMath::Min(Job->InteriorPass.ChangedCapacity, uint32(Cap));
	}
	Job->Pass.bFreshInputs = bPack;
	Job->Pass.Serial = PassSerial;
	Job->Result.BaseSerial = Serial;
	Job->Landed = MoveTemp(Landed);
	LayoutInputs = Inputs;
	EmptiedStreet = MoveTemp(Emptied);
	ENQUEUE_RENDER_COMMAND(CSCityLotsReslot)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	AddGpuWrite(Job);
	return true;
}

void FLotsGpu::Relist(TFunction<void(FLotsLaidOut&&)> Landed)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_LotsRelist);
	CurrentWrites++;
	const TSharedRef<FCSCityLots_Layout> Job = MakeShared<FCSCityLots_Layout>();
	Job->Mode = FCSCityLots_Layout::EMode::Relist;
	Job->Gpu = InFlight;
	Job->Data = Data;
	Job->Inputs = LayoutInputs.IsValid() ? LayoutInputs : TSharedPtr<FLotsLayoutInputs>(MakeShared<FLotsLayoutInputs>());
	Job->InteriorInputs = InteriorInputs;
	Job->Obstacles.Reserved = BaseReserved;
	Job->Obstacles.NumReserved = NumBaseReserved;
	Job->Obstacles.Frame = Frame;
	Job->Obstacles.Settings = Settings;
	Job->Obstacles.Roads = RoadSource;
	Job->Result.BaseSerial = Serial;
	Job->Landed = MoveTemp(Landed);
	ENQUEUE_RENDER_COMMAND(CSCityLotsRelist)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
	AddGpuWrite(Job);
}

void FLotsGpu::GrowBaseBounds(const FIntPoint& Tile)
{
	// The tile's square of the world grown by as far as a piece can land from it.
	const int32 Radius = FMath::Max(Frame.Radius, 1);
	BaseBounds += Frame.TileBox(Tile).ExpandBy(Radius * Frame.TileCm);
}

bool FLotsGpu::LandLayout(const FLotsLaidOut& Result)
{
	if (Result.BaseSerial != Serial) return false;
	if (Result.bPartial)
	{
		// Part of it laid out again: the rows that changed out of their base tiles, into their new ones (the box round them only grows).
		if (!Result.bRead || Result.bOverflow) return false;
		auto TakeOut = [this](int32 Row)
		{
			if (!RowTiles.IsValidIndex(Row) || RowTiles[Row].X == MIN_int32) return;
			if (TArray<int32>* There = ByTile.Find(RowTiles[Row]))
			{
				There->Remove(Row);
				if (There->Num() == 0) ByTile.Remove(RowTiles[Row]);
			}
			RowTiles[Row] = FIntPoint(MIN_int32, MIN_int32);
			NumLots--;
		};
		for (const int32 Row : Result.Gone) TakeOut(Row);
		for (const TPair<int32, FIntPoint>& Row : Result.Rows)
		{
			if (!RowTiles.IsValidIndex(Row.Key)) continue;
			TakeOut(Row.Key);
			RowTiles[Row.Key] = Row.Value;
			ByTile.FindOrAdd(Row.Value).Add(Row.Key);
			NumLots++;
			GrowBaseBounds(Row.Value);
		}
		return true;
	}
	// Not read back: what was held stays (a new base's: none, LayOut let it go).
	if (!Result.bRead) return false;
	ByTile.Reset();
	NumLots = 0;
	RowTiles.Init(FIntPoint(MIN_int32, MIN_int32), Rows);
	BaseBounds = FBox2D(ForceInit);
	bLanded = true;
	for (const TPair<int32, FIntPoint>& Row : Result.Rows)
	{
		if (!RowTiles.IsValidIndex(Row.Key)) continue;
		ByTile.FindOrAdd(Row.Value).Add(Row.Key);
		RowTiles[Row.Key] = Row.Value;
		NumLots++;
	}
	for (const TPair<FIntPoint, TArray<int32>>& Pair : ByTile) GrowBaseBounds(Pair.Key);
	return true;
}

bool FLotsGpu::BaseTileOf(int32 Row, FIntPoint& Out) const
{
	if (!RowTiles.IsValidIndex(Row) || RowTiles[Row].X == MIN_int32) return false;
	Out = RowTiles[Row];
	return true;
}

void FLotsGpu::BaseLotsIn(const FIntPoint& Tile, TArray<int32>& Out) const
{
	if (const TArray<int32>* Here = ByTile.Find(Tile)) Out.Append(*Here);
}

void FLotsGpu::BaseTiles(TArray<FIntPoint>& Out) const
{
	ByTile.GetKeys(Out);
}

TArray<int32> FLotsGpu::BaseLots() const
{
	TArray<int32> Out;
	Out.Reserve(NumLots);
	for (const TPair<FIntPoint, TArray<int32>>& Pair : ByTile) Out.Append(Pair.Value);
	Out.Sort();
	return Out;
}

FLotsCurrentSet FLotsGpu::CurrentSet() const
{
	FLotsCurrentSet Set;
	Set.Origin = Frame.Origin;
	Set.Data = Data;
	return Set;
}

FFacadeCellsIn FLotsGpu::CellsSource(double StoreyHeight) const
{
	FFacadeCellsIn Source;
	Source.Origin = Frame.Origin;
	Source.Storey = StoreyHeight;
	Source.Get = [Held = TSharedPtr<FLotsGpuData>(Data)](TRefCountPtr<FRDGPooledBuffer>& OutCells, uint32& OutWords)
	{
		if (!Held->Cells.IsValid() || Held->CellsWords == 0u) return false;
		OutCells = Held->Cells;
		OutWords = Held->CellsWords;
		return true;
	};
	return Source;
}

bool FLotsCurrentSet::Get(TRefCountPtr<FRDGPooledBuffer>& OutDerived, uint32& OutRows) const
{
	if (!Data || !Data->Derived.IsValid() || Data->NumLots == 0) return false;
	OutDerived = Data->Derived;
	OutRows = Data->NumLots;
	return true;
}

void FLotsGpu::NoteChanged(const FBox2D& Box)
{
	if (!Box.bIsValid) return;
	ChangedSincePack.Add(Box);
	if (ChangedSincePack.Num() <= 64) return;
	FBox2D Round(ForceInit);
	for (const FBox2D& One : ChangedSincePack) Round += One;
	ChangedSincePack = { Round };
}

void FLotsGpu::NoteRoad(uint64 Key, TConstArrayView<FVector> Points)
{
	if (RoadBoxes.Contains(Key)) RemoveRoad(Key);
	FBox2D Box(ForceInit);
	for (const FVector& Point : Points) Box += FVector2D(Point);
	RoadBoxes.Add(Key, Box);
	NoteChanged(Box);
}

void FLotsGpu::RemoveRoad(uint64 Key)
{
	FBox2D Was;
	if (RoadBoxes.RemoveAndCopyValue(Key, Was)) NoteChanged(Was);
}

void FLotsGpu::SetReserved(TConstArrayView<FPolygon> Plots, TConstArrayView<ELotsReserved> Kinds)
{
	ReservedRows.Reset();
	NumReserved = 0;
	// Kept half a Gap from (LayoutLots' ReservedGap); past eight corners, the smallest box round it. Each of its kind (a street's where none
	// is given).
	FVector2D Min;
	FVector2D Max;
	TArray<TPair<uint64, FBox2D>> Street;
	for (int32 I = 0; I < Plots.Num(); I++)
	{
		const ELotsReserved Kind = Kinds.IsValidIndex(I) ? Kinds[I] : ELotsReserved::Street;
		if (PackPolygonRows(Plots[I], Settings.Gap * 0.5, Frame.Origin, ReservedRows, Min, Max, uint32(Kind))) NumReserved++;
		if (Kind != ELotsReserved::Street || Plots[I].Num() == 0) continue;
		Street.Emplace(CityHash64(reinterpret_cast<const char*>(Plots[I].GetData()), uint32(Plots[I].Num() * sizeof(FVector2D))), FBox2D(Plots[I]));
	}
	// CityEditGpu wave 9 L8: a street's that came or went (by its corners) is what changed round it (the street layer is laid out round them).
	auto ByHash = [](const TPair<uint64, FBox2D>& A, const TPair<uint64, FBox2D>& B) { return A.Key < B.Key; };
	Street.Sort(ByHash);
	int32 Was = 0;
	int32 Now = 0;
	while (Was < StreetReserved.Num() || Now < Street.Num())
	{
		if (Was < StreetReserved.Num() && Now < Street.Num() && StreetReserved[Was].Key == Street[Now].Key)
		{
			Was++;
			Now++;
		}
		else if (Now >= Street.Num() || (Was < StreetReserved.Num() && StreetReserved[Was].Key < Street[Now].Key)) NoteChanged(StreetReserved[Was++].Value);
		else NoteChanged(Street[Now++].Value);
	}
	StreetReserved = MoveTemp(Street);
}

void FLotsGpu::SetPaths(TConstArrayView<FGroundPath> Paths)
{
	PathRows.Reset();
	NumPaths = 0;
	if (Paths.Num() > LotsMaxPaths) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity lots: %d ground paths, the plots kept off the first %d (LotsMaxPaths)"), Paths.Num(), LotsMaxPaths);
	for (const FGroundPath& Path : Paths.Left(LotsMaxPaths))
	{
		const FVector2D A = Path.A - Frame.Origin;
		const FVector2D B = Path.B - Frame.Origin;
		PathRows.Add(CSCityLots_Row(A.X, A.Y, B.X, B.Y));
		PathRows.Add(CSCityLots_Row(Path.HalfWidth, 0.0, 0.0, 0.0));
		NumPaths++;
	}
}

void FLotsGpu::SetRoadSource(FLotsRoadSource&& Source)
{
	RoadSource = MoveTemp(Source);
}

void FLotsGpu::SetDecoupled(bool bOn, const FLotsLayoutPlace& Ground, bool bProject, bool bPainted)
{
	bDecoupled = bOn;
	bProjected = bOn && bProject;
	bPaintedOnly = bProjected && bPainted;
	SeatGround = bOn ? Ground : FLotsLayoutPlace();
	if (!bOn) HiddenRows.Reset();
}

void FLotsGpu::SetHidden(TConstArrayView<uint64> Gone)
{
	// Each anchor's addresses (its right side's room from its first, then its left side's), past the interior layer's rows.
	HiddenRows.Reset();
	for (const uint64 Key : Gone)
	{
		const TArray<FStreetAnchor>* Anchors = StreetAnchors.Find(Key);
		if (!Anchors) continue;
		for (const FStreetAnchor& One : *Anchors)
		{
			if (One.Place.Row == INDEX_NONE) continue;
			const int64 First = int64(InteriorRows) + int64(One.Place.First);
			const int64 Last = FMath::Min<int64>(First + 2 * int64(One.Place.Room), int64(Rows));
			for (int64 Row = First; Row < Last; Row++) HiddenRows.Add(uint32(Row));
		}
	}
	HiddenRows.Sort();
	HiddenRows.SetNum(Algo::Unique(HiddenRows));
}

void FLotsGpu::Derive(TArray<int32>&& Lots, bool bBase, const TSharedPtr<FTerraceFieldGpu>& Terraces, double TerraceStep, const TSharedPtr<FBuildingMapsGpu>& BuildingMaps,
	double StoreyHeight, bool bSeat, TFunction<void(FLotsDerived&&)> Landed)
{
	CurrentWrites++;
	const TSharedRef<FCSCityLots_Derive> Job = MakeShared<FCSCityLots_Derive>();
	Job->Gpu = InFlight;
	Job->Data = Data;
	FCSCityLots_Obstacles& Obstacles = Job->Obstacles;
	Obstacles.Reserved = ReservedRows;
	Obstacles.NumReserved = NumReserved;
	Obstacles.Paths = PathRows;
	Obstacles.NumPaths = NumPaths;
	Obstacles.Terraces = Terraces;
	Obstacles.TerraceStep = TerraceStep;
	Obstacles.BuildingMaps = BuildingMaps;
	Obstacles.StoreyHeight = FMath::Max(StoreyHeight, 1.0);
	Obstacles.Frame = Frame;
	Obstacles.Settings = Settings;
	if (Manual) Obstacles.Manual = Manual->Rt;
	Obstacles.Roads = RoadSource;
	// CityEditGpu wave 12 D1: seated, on the ground the street layer was laid out on. CityEditGpu wave 12 D2: decoupled, on the ground as it is
	// now, the kit's plinth as it is now (the base was laid out with neither), the street rows hidden.
	Obstacles.bSeat = bSeat;
	if (bSeat) Obstacles.SeatGround = LotsGroundPlace(bDecoupled ? SeatGround : StreetPlace, Frame.Origin);
	Obstacles.bDecoupled = bSeat && bDecoupled;
	if (Obstacles.bDecoupled)
	{
		Obstacles.Settings.bPlinth = SeatGround.bPlinth;
		Obstacles.Hidden = HiddenRows;
	}
	// CityEditGpu wave 12 D6a: decoupled, projected as the network has it (SetDecoupled: CSCity.LotsProjectToRoads and a base over an area; at
	// the top of CSCityLotsGpu.h, Projected).
	Obstacles.bProject = Obstacles.bDecoupled && bProjected;
	// CityEditGpu_Plan.md item 17: its pushes keep off the cells with nothing painted (at the top of CSCityLotsGpu.h, PaintedOnly).
	Obstacles.bPaintedOnly = Obstacles.bProject && bPaintedOnly;
	Job->bBase = bBase;
	Job->Result.BaseSerial = Serial;
	// The street layer's rows first, then the interior layer's (CityEditGpu wave 9 L8): the street pieces this derive leaves cut those.
	Job->NumStreet = Lots.Num();
	if (InteriorRows > 0)
	{
		TArray<int32> Ordered;
		Ordered.Reserve(Lots.Num());
		for (const int32 Lot : Lots) if (Lot >= InteriorRows) Ordered.Add(Lot);
		Job->NumStreet = Ordered.Num();
		for (const int32 Lot : Lots) if (Lot < InteriorRows) Ordered.Add(Lot);
		Lots = MoveTemp(Ordered);
	}
	// CityEditGpu wave 12 D6a: projected, the interior rows of the base tiles ProjectRing round the interior rows asked for that are not asked
	// for themselves, ascending: stage 1 alone works them out, for the records the rows asked for read.
	if (Obstacles.bProject && InteriorRows > 0 && Rows > 0)
	{
		TBitArray<> Asked(false, Rows);
		TSet<FIntPoint> Tiles;
		for (const int32 Lot : Lots)
		{
			if (Lot < 0 || Lot >= Rows) continue;
			Asked[Lot] = true;
			FIntPoint Tile;
			if (Lot < InteriorRows && BaseTileOf(Lot, Tile)) Tiles.Add(Tile);
		}
		const int32 Ring = ProjectRing();
		TSet<FIntPoint> Seen;
		for (const FIntPoint& Tile : Tiles)
		{
			for (int32 Y = -Ring; Y <= Ring; Y++)
			{
				for (int32 X = -Ring; X <= Ring; X++)
				{
					bool bSeen = false;
					const FIntPoint Near = Tile + FIntPoint(X, Y);
					Seen.Add(Near, &bSeen);
					const TArray<int32>* Here = bSeen ? nullptr : ByTile.Find(Near);
					if (!Here) continue;
					for (const int32 Row : *Here) if (Row >= 0 && Row < InteriorRows && !Asked[Row]) Job->Halo.Add(uint32(Row));
				}
			}
		}
		Job->Halo.Sort();
	}
	const bool bRead = Lots.Num() > 0 && Rows > 0;
	if (bRead)
	{
		Job->Result.Lots = Lots;
		Job->Lots = MoveTemp(Lots);
		Job->Landed = MoveTemp(Landed);
		ENQUEUE_RENDER_COMMAND(CSCityLotsDerive)([Job](FRHICommandListImmediate& RHICmdList) { Job->Run(RHICmdList); });
		AddGpuWrite(Job);
		return;
	}
	// Nothing to read back: landed now.
	FLotsDerived Empty;
	Empty.BaseSerial = Serial;
	Empty.bRead = true;
	if (Landed) Landed(MoveTemp(Empty));
}

int32 FLotsGpu::ProjectRing() const
{
	// A record's box (its piece within its base plot, grown by R and a Gap: G) meets a strip's box (the plot's rectangle grown by G every way and
	// by its reach in front) only where their base plots' middles lie within an interior plot's diagonal, its reach and three times G of each
	// other each way (a rectangle's box reaches no further each way from its middle than half its diagonal); base tiles that far apart at most.
	const double Grow = double(CSCityLots_ProjectOf(Settings).Y);
	const double Apart = FMath::Max(Settings.InteriorDiagonal, 0.0) + FMath::Max(Settings.InteriorReach, 0.0) + 3.0 * Grow;
	return FMath::Max(1, FMath::CeilToInt32(Apart / FMath::Max(Frame.TileCm, 1.0)));
}

FLotsPrintInputs FLotsGpu::PrintInputs(const TSharedPtr<FFacadeFieldGpu>& Field, uint64 LotsSeed, uint64 FieldSeed) const
{
	FLotsPrintInputs In;
	In.Data = Data;
	In.Field = Field;
	In.OriginFieldCell = FIntPoint(FMath::RoundToInt32(Frame.Origin.X / 400.0), FMath::RoundToInt32(Frame.Origin.Y / 400.0));
	In.Radius = FMath::Max(Frame.Radius, 1);
	In.LotsSeed = LotsSeed;
	In.FieldSeed = FieldSeed;
	In.Frame = Frame;
	In.Settings = Settings;
	In.Reserved = ReservedRows;
	if (Manual) In.Manual = Manual->Rt;
	In.Roads = RoadSource;
	return In;
}

TArray<FLot> FLotsGpu::ReadBaseForTest(int32 RowsToRead, TArray<int32>* OutRows) const
{
	TArray<uint32> Words;
	const TSharedRef<FLotsGpuData> Held = Data;
	const uint32 Asked = uint32(FMath::Max(RowsToRead, 0));
	ENQUEUE_RENDER_COMMAND(CSCityLotsReadBaseForTest)([Held, Asked, &Words](FRHICommandListImmediate& RHICmdList)
	{
		const uint32 Count = FMath::Min(Held->NumLots, Asked);
		if (!Held->Base.IsValid() || Count == 0) return;
		const uint32 Bytes = Count * CSCityLots_BaseStride * sizeof(FUintVector4);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLots.ReadBaseForTest"));
		FRHIGPUBufferReadback Back(TEXT("CSCityLots.BaseReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, GraphBuilder.RegisterExternalBuffer(Held->Base), Bytes);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Read = Back.Lock(Bytes))
		{
			Words.SetNumUninitialized(int32(Bytes / sizeof(uint32)));
			FMemory::Memcpy(Words.GetData(), Read, Bytes);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	// The rows with a plot, by id (a row is a candidate's address: their order says nothing).
	TArray<FLot> Out;
	TArray<int32> RowOf;
	const int32 Stride = int32(CSCityLots_BaseStride) * 4;
	for (int32 Row = 0; Row + Stride <= Words.Num(); Row += Stride)
	{
		FLot Lot;
		if (!LotFromBaseRow(Words.GetData() + Row, Frame.Origin, Lot)) continue;
		Out.Add(MoveTemp(Lot));
		RowOf.Add(Row / Stride);
	}
	if (!OutRows)
	{
		Out.Sort([](const FLot& A, const FLot& B) { return A.Id < B.Id; });
		return Out;
	}
	TArray<int32> Order;
	Order.SetNumUninitialized(Out.Num());
	for (int32 I = 0; I < Order.Num(); I++) Order[I] = I;
	Order.Sort([&Out, &RowOf](int32 A, int32 B) { return Out[A].Id != Out[B].Id ? Out[A].Id < Out[B].Id : RowOf[A] < RowOf[B]; });
	TArray<FLot> Sorted;
	Sorted.Reserve(Out.Num());
	OutRows->Reset(Out.Num());
	for (const int32 I : Order)
	{
		Sorted.Add(MoveTemp(Out[I]));
		OutRows->Add(RowOf[I]);
	}
	return Sorted;
}

void FLotsGpu::AttachCellsForTest(TArray<uint32>&& Words, TConstArrayView<int32> PlotRows, TConstArrayView<uint32> Refs)
{
	TArray<uint32> Pairs;
	for (int32 I = 0; I < FMath::Min(PlotRows.Num(), Refs.Num()); I++)
	{
		if (PlotRows[I] < 0) continue;
		Pairs.Add(uint32(PlotRows[I]));
		Pairs.Add(Refs[I]);
	}
	const TSharedRef<FLotsGpuData> Held = Data;
	ENQUEUE_RENDER_COMMAND(CSCityLotsAttachCellsForTest)([Held, Words = MoveTemp(Words), Pairs = MoveTemp(Pairs)](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLots.AttachCellsForTest"));
		Held->Cells.SafeRelease();
		Held->CellsWords = 0;
		if (Words.Num() > 0)
		{
			FRDGBufferDesc PoolDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(Words.Num()));
			PoolDesc.Usage |= EBufferUsageFlags::SourceCopy;
			const FRDGBufferRef Pool = GraphBuilder.CreateBuffer(PoolDesc, TEXT("CSCityLots.Cells"));
			GraphBuilder.QueueBufferUpload(Pool, Words.GetData(), Words.Num() * sizeof(uint32));
			GraphBuilder.QueueBufferExtraction(Pool, &Held->Cells);
			Held->CellsWords = uint32(Words.Num());
		}
		const uint32 Count = uint32(Pairs.Num() / 2);
		if (Count > 0 && Held->Base.IsValid())
		{
			FCSCityLotsCellsAttachCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsCellsAttachCS::FParameters>();
			Params->LotsBaseRW = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(Held->Base, TEXT("CSCityLots.Base")));
			Params->LotsCellsRefs = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Pairs, TEXT("CSCityLots.CellsRefs"), false, true).SRV;
			Params->LotsNumCellsRefs = Count;
			Params->LotsNumRows = uint32(Held->Base->GetSize() / (CSCityLots_BaseStride * sizeof(FUintVector4)));
			TShaderMapRef<FCSCityLotsCellsAttachCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.CellsAttach (%u rows)", Count), Shader, Params, FIntVector(FMath::DivideAndRoundUp(Count, 64u), 1, 1));
		}
		GraphBuilder.Execute();
	});
	FlushRenderingCommands();
}

TArray<uint32> FLotsGpu::ReadCellsForTest() const
{
	TArray<uint32> Words;
	const TSharedRef<FLotsGpuData> Held = Data;
	ENQUEUE_RENDER_COMMAND(CSCityLotsReadCellsForTest)([Held, &Words](FRHICommandListImmediate& RHICmdList)
	{
		if (!Held->Cells.IsValid() || Held->CellsWords == 0) return;
		const uint32 Bytes = Held->CellsWords * sizeof(uint32);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityLots.ReadCellsForTest"));
		FRHIGPUBufferReadback Back(TEXT("CSCityLots.CellsReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, GraphBuilder.RegisterExternalBuffer(Held->Cells), Bytes);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Read = Back.Lock(Bytes))
		{
			Words.SetNumUninitialized(int32(Held->CellsWords));
			FMemory::Memcpy(Words.GetData(), Read, Bytes);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	return Words;
}

void AddLotsPrintPass(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	const int32 Count = Candidates.Num();
	if (Count == 0 || !In.Data) return;
	const FLotsGpuData& D = *In.Data;
	FCSCityLotsTilePrintCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityLotsTilePrintCS::FParameters>();
	Params->LotsPrintCandidates = Buffers.Candidates;
	const bool bLots = D.Derived.IsValid() && D.Order.IsValid() && D.TileIndex.IsValid() && D.NumLots > 0;
	Params->LotsDerivedIn = bLots ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Derived, TEXT("CSCityLots.Derived"))) : CSCityLots_None4(GraphBuilder, TEXT("CSCityLots.NoDerived"));
	Params->LotsOrder = bLots ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Order, TEXT("CSCityLots.Order"))) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoOrder"));
	if (bLots) Params->LotsTileIndex = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.TileIndex, TEXT("CSCityLots.TileIndex")));
	else
	{
		static const TArray<FUintVector2> NoIndex = { FUintVector2(0u, 0u) };
		Params->LotsTileIndex = CSHelper::CreateUploadedStructuredBuffer<FUintVector2>(GraphBuilder, NoIndex, TEXT("CSCityLots.NoTileIndex"), false, true).SRV;
	}
	Params->LotsIndexRect = bLots ? D.IndexRect : FIntVector4(0, 0, 0, 0);
	Params->LotsRadius = In.Radius;
	Params->LotsNumCandidates = uint32(Count);
	const int32 GroupsX = FMath::Min(Count, 65535);
	Params->LotsGroupsX = uint32(GroupsX);
	const FFieldBinding Field = BindField(GraphBuilder, In.Field.Get());
	Params->LotsFieldTable = Field.Table;
	Params->LotsFieldPages = Field.Pages;
	Params->LotsFieldStyles = Field.Styles;
	Params->LotsFieldBox = Field.Box;
	Params->LotsFieldOn = Field.On;
	Params->LotsFieldStylesOn = Field.StylesOn;
	Params->LotsOriginFieldCell = In.OriginFieldCell;
	Params->LotsSeeds = FUintVector4(uint32(In.LotsSeed), uint32(In.LotsSeed >> 32), uint32(In.FieldSeed), uint32(In.FieldSeed >> 32));
	Params->LotsPrints = Buffers.Fingerprints;
	Params->LotsPayloads = Buffers.Payloads;
	// CityBitmapLayout_Plan.md step 1: the cut shapes the shaped pieces name.
	const bool bCells = D.Cells.IsValid() && D.CellsWords > 0u;
	Params->LotsCellsIn = bCells ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Cells, TEXT("CSCityLots.Cells"))) : CSCityLots_None1(GraphBuilder, TEXT("CSCityLots.NoCells"));
	Params->LotsCellsWords = bCells ? D.CellsWords : 0u;
	TShaderMapRef<FCSCityLotsTilePrintCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityLots.TilePrint (%d tiles)", Count), Shader, Params, FIntVector(GroupsX, FMath::DivideAndRoundUp(Count, GroupsX), 1));
}

void AddLotsAirPasses(FRDGBuilder& GraphBuilder, const FLotsPrintInputs& In, const FAirLotsPlan& Plan, TConstArrayView<FGpuDirtyCandidate> Candidates, const FGpuDirtyPassBuffers& Buffers)
{
	// With no anchor to lay out, what changed of the anchors still goes in.
	if (Candidates.Num() == 0 || !In.Data || (Plan.IsEmpty() && !Plan.Writes)) return;
	const FLotsGpuData& D = *In.Data;
	FAirLotsGraphInputs Graph;
	// The roads (CityEditGpu P8 step 3): the road map the scan was started with, its prefabs' table beside it (none: the plan's own, none).
	Graph.RoadMap = In.Roads.Map.Get();
	Graph.Clearance = &In.Roads.Clearance;
	if (D.Derived.IsValid() && D.NumLots > 0)
	{
		Graph.Pieces = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(D.Derived, TEXT("CSCityLots.Derived")));
		Graph.NumPieceItems = D.NumLots * uint32(LotPieces);
	}
	Graph.Field = In.Field.Get();
	Graph.OriginFieldCell = In.OriginFieldCell;
	// CityLotEdit: the field's manual buildings, after the plan's polygons, grown as the derive grows them.
	Graph.Manual = In.Manual.Get();
	Graph.ManualGrowBy = In.Settings.Gap * 0.5;
	uint32 Words = 0;
	const FRDGBufferRef List = AddAirLotsPasses(GraphBuilder, Plan, Graph, Candidates, Buffers.Fingerprints, uint32(LotsLanes) * 2u, Words);
	if (!List || !Buffers.ExtraOut || !Buffers.ExtraWordsOut) return;
	*Buffers.ExtraOut = List;
	*Buffers.ExtraWordsOut = Words;
}

namespace
{
// CityEditGpu wave 12 D5 (Saved\CityEditGpu_Wave12\D\measure): the batch plots' numbers its measurement reads and nothing else shows, for every
// road network of an editor world: the rows (a candidate address each), base plots and interior rows; the interior layer's pieces and an
// anchor's room, the facing layer's tiles and a tile's anchors; the layouts, relayouts and reslots, what they left out, the derives' last
// count, what is held for the road map; the hints. Then the bytes the plots' jobs have read back since the editor started, and (CityEditGpu
// wave 12 D6a) the projected derives' pieces since then, of every network. A line each in the log; with a file, the same as one JSON object
// there. Game thread reads only: nothing waits for the GPU.
void CSCityLots_Report(const TArray<FString>& Args)
{
	TArray<FString> Networks;
	for (TObjectIterator<ACSRoadNetworkActor> It; It; ++It)
	{
		const ACSRoadNetworkActor* Network = *It;
		const UWorld* World = IsValid(Network) && !Network->IsTemplate() ? Network->GetWorld() : nullptr;
		if (!World || World->WorldType != EWorldType::Editor) continue;
		const FLotsGpu* Plots = Network->CurrentLotsGpu();
		const FInteriorLayout* Interior = Plots ? Plots->InteriorForTest() : nullptr;
		const FFacingInteriorLayout* Facing = Interior ? Interior->Facing.Get() : nullptr;
		const FIntVector Relayouts = Network->LotRelayoutsForTest();
		const FIntVector Held = Network->LotsHeldForTest();
		FString Hints = TEXT("null");
#if WITH_EDITOR
		if (const FLotHints* State = Network->LotHintStateForTest()) Hints = FString::Printf(TEXT("{\"capacity\":%u,\"cap\":%u,\"keyed\":%u,\"left_out\":%u,\"writes\":%u,\"refocuses\":%d}"),
			State->Capacity, State->FittedCap, State->Keyed, State->LeftOut, State->Writes, State->Refocuses);
#endif
		Networks.Add(FString::Printf(TEXT("{\"network\":\"%s\",\"base_serial\":%u,\"rows\":%d,\"base_plots\":%d,\"interior_rows\":%d,\"interior_pieces\":%d,\"room\":%u,")
			TEXT("\"facing_tiles\":%d,\"facing_per_tile\":%u,\"base_layouts\":%d,\"relayouts\":%d,\"relaid_rows\":%d,\"left_out\":%d,\"reslots\":%d,\"reslot_pending\":%s,")
			TEXT("\"pending\":%s,\"last_derived\":%d,\"overflows\":%d,\"held\":[%d,%d,%d],\"hints\":%s}"),
			*Network->GetName(), Plots ? Plots->BaseSerial() : 0u, Plots ? Plots->NumRows() : 0, Plots ? Plots->NumBaseLots() : 0, Plots ? Plots->NumInteriorRows() : 0,
			Interior ? Interior->NumPieces : 0, Interior ? Interior->Room : 0u, Facing ? Facing->Tiles.Num() : 0, Facing ? Facing->PerTile : 0u,
			Network->LotBasesForTest(), Relayouts.X, Relayouts.Y, Relayouts.Z, Network->LotReslotsForTest(), Network->IsReslotPendingForTest() ? TEXT("true") : TEXT("false"),
			Network->IsLotsPendingForTest() ? TEXT("true") : TEXT("false"), Network->LotsDerivedForTest(), Network->LotsOverflowsForTest(), Held.X, Held.Y, Held.Z, *Hints));
		UE_LOG(LogCSRoadNet, Display, TEXT("CSCity.LotsReport %s"), *Networks.Last());
	}
	const uint64 Bytes = CSCityLots_ReadbackBytes.load(std::memory_order_relaxed);
	const uint64 Reads = CSCityLots_Readbacks.load(std::memory_order_relaxed);
	UE_LOG(LogCSRoadNet, Display, TEXT("CSCity.LotsReport read back %llu bytes in %llu reads; %d networks"), Bytes, Reads, Networks.Num());
	// CityEditGpu wave 12 D6a: the projected derives' pieces since the editor started (CSCityLots_NoteProjected).
	uint64 Projected[uint8(ECSCityLots_ProjectCount::Num)];
	for (uint8 I = 0; I < uint8(ECSCityLots_ProjectCount::Num); I++) Projected[I] = CSCityLots_ProjectCounts[I].load(std::memory_order_relaxed);
	const FString ProjectedJson = FString::Printf(TEXT("{\"pieces\":%llu,\"moved\":%llu,\"pushed\":%llu,\"crowded\":%llu,\"levels\":[%llu,%llu,%llu],\"overflows\":%llu}"),
		Projected[0], Projected[1], Projected[2], Projected[3], Projected[4], Projected[5], Projected[6], Projected[7]);
	UE_LOG(LogCSRoadNet, Display, TEXT("CSCity.LotsReport projected %s"), *ProjectedJson);
	if (Args.Num() == 0) return;
	const FString Json = FString::Printf(TEXT("{\"readback_bytes\":%llu,\"readbacks\":%llu,\"projected\":%s,\"networks\":[%s]}\n"), Bytes, Reads, *ProjectedJson,
		*FString::Join(Networks, TEXT(",")));
	if (!FFileHelper::SaveStringToFile(Json, *Args[0])) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity.LotsReport: could not write %s"), *Args[0]);
}

FAutoConsoleCommand CSCityLots_ReportCommand(
	TEXT("CSCity.LotsReport"),
	TEXT("The batch plots' numbers (CityEditGpu wave 12 D5's measurement): each road network's rows, base plots, interior rows, facing tiles and room, ")
	TEXT("layouts, reslots and what they left out, its hints; the bytes the plots' jobs have read back since the editor started; the projected ")
	TEXT("derives' pieces since then (CSCity.LotsProjectToRoads: moved, pushed, crowded, at each fallback level, kept for too many obstacles). A line ")
	TEXT("each in the log; CSCity.LotsReport <file>: the same as JSON in that file."),
	FConsoleCommandWithArgsDelegate::CreateStatic(&CSCityLots_Report));
}
}
