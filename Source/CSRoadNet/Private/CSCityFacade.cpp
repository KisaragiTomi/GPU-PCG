#include "CSCityFacade.h"

#include "ComputeShaderGenerateHelper.h"
#include "Containers/Ticker.h"
#include "CSCityFieldActor.h"
#include "CSCityGpuWrite.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSMeshWrite.h"
#include "CSRoadNet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "GlobalShader.h"
#include "Hash/xxhash.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

static_assert(CSCity::FacadeAllSlots <= CSCity::MaxGpuWriteSlots, "every facade slot needs its buffers in FFacadeGpu");

const FCSCityFacadeModule& UCSCityFacadeKit::Module(int32 Slot) const
{
	if (Slot >= CSCity::FacadePipeSlot)
	{
		switch (CSCity::EFacadePipePiece(FMath::Clamp(Slot - CSCity::FacadePipeSlot, 0, 3)))
		{
		case CSCity::EFacadePipePiece::Elbow: return Pipes.Elbow;
		case CSCity::EFacadePipePiece::Tee: return Pipes.Tee;
		case CSCity::EFacadePipePiece::Bracket: return Pipes.Bracket;
		default: return Pipes.Straight;
		}
	}
	// A corner style's piece; the kit's own (Auto) are its slots below.
	ECSCityCornerStyle Style = ECSCityCornerStyle::Auto;
	CSCity::EFacadeCornerPiece Piece = CSCity::EFacadeCornerPiece::Corner;
	if (CSCity::FacadeCornerOfSlot(Slot, Style, Piece) && Style != ECSCityCornerStyle::Auto)
	{
		const FCSCityCornerSet* Sets[CSCity::FacadeCornerStyles] = { &SquareCorners, &ChamferCorners, &RoundCorners, &RoundLargeCorners };
		const FCSCityCornerSet& Set = *Sets[int32(Style) - 1];
		switch (Piece)
		{
		case CSCity::EFacadeCornerPiece::Roof: return Set.RoofCorner;
		case CSCity::EFacadeCornerPiece::Parapet: return Set.ParapetCorner;
		case CSCity::EFacadeCornerPiece::Plinth: return Set.PlinthCorner;
		default: return Set.Corner;
		}
	}
	switch (CSCity::EFacadeSlot(Slot))
	{
	case CSCity::EFacadeSlot::Window: return Window;
	case CSCity::EFacadeSlot::Door: return Door;
	case CSCity::EFacadeSlot::Corner: return Corner;
	case CSCity::EFacadeSlot::Parapet: return Parapet;
	case CSCity::EFacadeSlot::Roof: return Roof;
	case CSCity::EFacadeSlot::CornerInner: return CornerInner;
	case CSCity::EFacadeSlot::GroundWall: return GroundWall;
	case CSCity::EFacadeSlot::GroundWindow: return GroundWindow;
	case CSCity::EFacadeSlot::RoofCorner: return RoofCorner;
	case CSCity::EFacadeSlot::ParapetCorner: return ParapetCorner;
	case CSCity::EFacadeSlot::Soffit: return Soffit;
	case CSCity::EFacadeSlot::Column: return Column;
	case CSCity::EFacadeSlot::Plinth: return Plinth;
	case CSCity::EFacadeSlot::PlinthCorner: return PlinthCorner;
	case CSCity::EFacadeSlot::Platform: return Platform;
	case CSCity::EFacadeSlot::Stair: return Stair;
	default: return Wall;
	}
}

UCSCityFacadeKit* UCSCityFacadeKit::Default()
{
	return LoadObject<UCSCityFacadeKit>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Houses/Facade/DA_FacadeKit_Simple.DA_FacadeKit_Simple"));
}

namespace CSCity
{
// A bank's rows in the prepare pass's FacadeBanks and its words in the banks' stats (CSCityFacade.usf's FACADE_BANK_F, FACADE_BANK_STATS;
// they come from here). CityEditGpu wave 12 W2: a row of its corner pieces' widths, a word of its buildings too narrow for two bays, and
// one of those dropped as too narrow for their corners (FFacadeBankResult::Dropped).
inline constexpr int32 FacadeBankRows = 6;
inline constexpr int32 FacadeBankStatWords = 11;
// What a building's mass row 0's top 3 bits hold when it was dropped as too narrow for its corners (CSCityFacade.usf's FACADE_MASS_DROPPED;
// FFacadeMassing::bDropped): past the corner style it was made to take + 1.
inline constexpr uint32 FacadeMassDropped = 7u;
static_assert(uint32(FacadePlainCorner) + 1u < FacadeMassDropped && FacadeMassDropped < 8u, "past the corner styles + 1, in 3 bits");
// The passes' dispatches are rows of this many groups of 64 (CSCityFacade.usf's FACADE_GROUP_ROW, FacadeThreadIndex): no dimension of one
// has more than D3D12's 65535 groups however many threads it runs.
inline constexpr uint32 FacadeGroupRow = 4096;
// The most banks a write has: its own kit, then a style kit each.
inline constexpr int32 FacadeMaxBanks = 1 + ACSCityFieldActor::MaxBuildingStyle;
// The prepare pass's rules as FacadeCornerBays, FacadeLeastBays and FacadeLeastSize have them, in float as it has them
// (CSCityFacadeShared.ush): a building's bays across or deep at most (FACADE_MAX_BAYS), how far past a tie it counts a corner taking a bay
// more (MASS_EAT_SLACK), the bays a wall keeps besides what its corners take (FACADE_MIN_WALL), the share of a bay from which a corner's
// piece takes one (MASS_EAT_FROM), the share of the kit's bay none may be under (MASS_LEAST_BAY), and the counts it tries along an axis
// (MASS_LEAST_STEPS).
inline constexpr int32 FacadeMaxBays = FACADE_MAX_BAYS;
inline constexpr float FacadeEatSlack = float(MASS_EAT_SLACK);
inline constexpr int32 FacadeMinWall = FACADE_MIN_WALL;
inline constexpr float FacadeEatFrom = float(MASS_EAT_FROM);
inline constexpr float FacadeLeastBay = float(MASS_LEAST_BAY);
inline constexpr int32 FacadeLeastSteps = MASS_LEAST_STEPS;
// CityBitmapLayout_Plan.md step 2: a drawn building's words in a write's mass cells (CSCityFacadeShared.ush's FACADE_DRAWN_WORDS, a byte a bay
// of the largest grid), and the most drawn buildings a write tells apart (each one's index + 1 in its asked word, ASKED_DRAWN_MASK at most).
inline constexpr uint32 FacadeDrawnWords = FACADE_DRAWN_WORDS;
inline constexpr uint32 FacadeMaxDrawn = ASKED_DRAWN_MASK;
static_assert(FacadeDrawnWords * 4u == uint32(FACADE_MAX_BAYS) * uint32(FACADE_MAX_BAYS), "a byte a bay of the largest grid");

// What C++ has its own names for, numbered as the passes number it (CSCityFacadeShared.ush): the slots, a corner style's pieces and the
// pipes' (CSCityFacade.h), the corner styles and the massing's shapes, stacks and overhangs (CSCityFacadeKit.h), and the field's cells.
static_assert(uint32(EFacadeSlot::Wall) == FACADE_WALL && uint32(EFacadeSlot::Window) == FACADE_WINDOW && uint32(EFacadeSlot::Door) == FACADE_DOOR
	&& uint32(EFacadeSlot::Corner) == FACADE_CORNER && uint32(EFacadeSlot::Parapet) == FACADE_PARAPET && uint32(EFacadeSlot::Roof) == FACADE_ROOF
	&& uint32(EFacadeSlot::CornerInner) == FACADE_CORNER_INNER && uint32(EFacadeSlot::GroundWall) == FACADE_GROUND_WALL
	&& uint32(EFacadeSlot::GroundWindow) == FACADE_GROUND_WINDOW && uint32(EFacadeSlot::RoofCorner) == FACADE_ROOF_CORNER
	&& uint32(EFacadeSlot::ParapetCorner) == FACADE_PARAPET_CORNER && uint32(EFacadeSlot::Soffit) == FACADE_SOFFIT
	&& uint32(EFacadeSlot::Column) == FACADE_COLUMN && uint32(EFacadeSlot::Plinth) == FACADE_PLINTH && uint32(EFacadeSlot::PlinthCorner) == FACADE_PLINTH_CORNER
	&& uint32(EFacadeSlot::Platform) == FACADE_PLATFORM && uint32(EFacadeSlot::Stair) == FACADE_STAIR && uint32(EFacadeSlot::Stair) + 1u == FACADE_STYLE_SLOTS,
	"the slots as the passes number them");
static_assert(uint32(EFacadeCornerPiece::Corner) == PIECE_CORNER && uint32(EFacadeCornerPiece::Roof) == PIECE_ROOF
	&& uint32(EFacadeCornerPiece::Parapet) == PIECE_PARAPET && uint32(EFacadeCornerPiece::Plinth) == PIECE_PLINTH, "a corner style's pieces as the passes number them");
static_assert(uint32(EFacadePipePiece::Straight) == 0u && uint32(FacadePipeSlot) + uint32(EFacadePipePiece::Elbow) == FACADE_PIPE_ELBOW
	&& uint32(FacadePipeSlot) + uint32(EFacadePipePiece::Tee) == FACADE_PIPE_TEE && uint32(FacadePipeSlot) + uint32(EFacadePipePiece::Bracket) == FACADE_PIPE_BRACKET,
	"the pipes' pieces as the passes number them");
static_assert(uint32(ECSCityCornerStyle::Auto) == 0u && uint32(ECSCityCornerStyle::RoundLarge) + 1u == uint32(FACADE_STYLES), "the corner styles, the kit's own first");
static_assert(uint32(ECSCityMassShape::Auto) == SHAPE_AUTO && uint32(ECSCityMassShape::Box) == SHAPE_BOX && uint32(ECSCityMassShape::L) == SHAPE_L
	&& uint32(ECSCityMassShape::U) == SHAPE_U && uint32(ECSCityMassShape::T) == SHAPE_T && uint32(ECSCityMassShape::Courtyard) == SHAPE_COURTYARD
	&& uint32(ECSCityMassShape::Drawn) == SHAPE_DRAWN && SHAPE_DRAWN <= MASS_KIND_MASK, "the massing's shapes as the passes number them");
static_assert(uint32(ECSCityMassStack::Auto) == STACK_AUTO && uint32(ECSCityMassStack::None) == STACK_NONE && uint32(ECSCityMassStack::Setback) == STACK_SETBACK
	&& uint32(ECSCityMassStack::PodiumTower) == STACK_PODIUM && uint32(ECSCityMassStack::Overhang) == STACK_OVERHANG, "the massing's stacks as the passes number them");
static_assert(uint32(ECSCityMassOverhang::Auto) == OVERHANG_AUTO && uint32(ECSCityMassOverhang::Front) == OVERHANG_FRONT
	&& uint32(ECSCityMassOverhang::Sides) == OVERHANG_SIDES && uint32(ECSCityMassOverhang::FrontAndSides) == OVERHANG_FRONT_SIDES
	&& uint32(ECSCityMassOverhang::AllRound) == OVERHANG_ALL, "the overhangs as the passes number them");
static_assert(ACSCityFieldActor::CellCm == FACADE_FIELD_CELL, "the field's cells as the passes read the field");
// The bitfields CSCityFacade_Inputs and CSCityFacade_BankRows pack as CSCityFacadeShared.ush lays them out (ASKED_*, MASS_HAS_*): every
// value within its field, and no two fields on the same bits (masks sum to their OR only when no two share one).
static_assert(uint32(ECSCityMassShape::Courtyard) <= ASKED_KIND_MASK && uint32(ECSCityMassStack::Overhang) <= ASKED_KIND_MASK
	&& uint32(ECSCityMassOverhang::AllRound) <= ASKED_KIND_MASK && uint32(ECSCityCornerStyle::RoundLarge) <= ASKED_STYLE_MASK, "what a building asks for, each within its field");
static_assert((ASKED_KIND_MASK << ASKED_SHAPE_SHIFT) + (ASKED_KIND_MASK << ASKED_STACK_SHIFT) + (ASKED_KIND_MASK << ASKED_OVERHANG_SHIFT) + (1u << ASKED_LOCKED_SHIFT)
	+ (ASKED_STYLE_MASK << ASKED_STYLE_SHIFT) + (1u << ASKED_AIR_SHIFT) + (ASKED_STOREY_MASK << ASKED_STOREY_SHIFT) + (ASKED_DRAWN_MASK << ASKED_DRAWN_SHIFT)
	== ((ASKED_KIND_MASK << ASKED_SHAPE_SHIFT) | (ASKED_KIND_MASK << ASKED_STACK_SHIFT) | (ASKED_KIND_MASK << ASKED_OVERHANG_SHIFT) | (1u << ASKED_LOCKED_SHIFT)
	| (ASKED_STYLE_MASK << ASKED_STYLE_SHIFT) | (1u << ASKED_AIR_SHIFT) | (ASKED_STOREY_MASK << ASKED_STOREY_SHIFT) | (ASKED_DRAWN_MASK << ASKED_DRAWN_SHIFT)),
	"the asked word's fields on bits of their own");
static_assert(MASS_HAS_WALL + MASS_HAS_WINDOW + MASS_HAS_DOOR + MASS_HAS_GROUND_WALL + MASS_HAS_GROUND_WINDOW + MASS_HAS_PLATFORM
	== (MASS_HAS_WALL | MASS_HAS_WINDOW | MASS_HAS_DOOR | MASS_HAS_GROUND_WALL | MASS_HAS_GROUND_WINDOW | MASS_HAS_PLATFORM), "a bank's has bits, a bit each");
}

// What every pass of CSCityFacade.usf is compiled with: which pass it is, and the numbers it shares with this file.
static void CSCityFacade_Environment(FShaderCompilerEnvironment& OutEnvironment, int32 Pass)
{
	OutEnvironment.SetDefine(TEXT("FACADE_PASS"), Pass);
	OutEnvironment.SetDefine(TEXT("FACADE_BANK_F"), CSCity::FacadeBankRows);
	OutEnvironment.SetDefine(TEXT("FACADE_BANK_STATS"), CSCity::FacadeBankStatWords);
	OutEnvironment.SetDefine(TEXT("FACADE_MASS_DROPPED"), CSCity::FacadeMassDropped);
	OutEnvironment.SetDefine(TEXT("FACADE_GROUP_ROW"), CSCity::FacadeGroupRow);
	OutEnvironment.SetDefine(TEXT("FACADE_SHAPE_MASK_ROWS"), CSCity::FacadeShapeMaskRows);
}

// A global shader of CSCityFacade.usf: its FACADE_PASS.
#define CSCITY_FACADE_SHADER(Pass) \
	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); } \
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment) \
	{ \
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment); \
		CSCityFacade_Environment(OutEnvironment, Pass); \
	}

// What every pass reads: the buildings, the field, and the numbers of the bank it puts together (the prepare and scan passes are every
// bank's: they read the banks' own table, FacadeBanks). The passes after the prepare pass read the drawn buildings' bays it wrote too
// (FacadeMassCells; none in the prepare pass, which writes them).
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityFacadeCommon, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FacadeBuildingsF)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeBuildingsU)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeMassCells)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeFieldTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeFieldPages)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeFieldStyles)
	SHADER_PARAMETER(FIntVector4, FacadeFieldBox)
	SHADER_PARAMETER(uint32, FacadeFieldOn)
	SHADER_PARAMETER(uint32, FacadeFieldStylesOn)
	SHADER_PARAMETER(uint32, FacadeBank)
	SHADER_PARAMETER(uint32, FacadeNumBanks)
	SHADER_PARAMETER(uint32, FacadeStyleKits)
	SHADER_PARAMETER(uint32, FacadeCountsBase)
	SHADER_PARAMETER(FVector4f, FacadeOrigin)
	SHADER_PARAMETER(uint32, FacadeNumBuildings)
	SHADER_PARAMETER_ARRAY(FVector4f, FacadeSlotMin, [CSCity::FacadeSlots])
	SHADER_PARAMETER_ARRAY(FVector4f, FacadeSlotSize, [CSCity::FacadeSlots])
	SHADER_PARAMETER(FVector4f, FacadeShapeWeights)
	SHADER_PARAMETER(FVector4f, FacadeChances)
	SHADER_PARAMETER(float, FacadeStorey)
	SHADER_PARAMETER(float, FacadeGround)
	SHADER_PARAMETER(float, FacadeParapet)
	SHADER_PARAMETER(float, FacadePlinthSink)
	SHADER_PARAMETER(float, FacadeWindowChance)
	SHADER_PARAMETER(float, FacadeSideWindowChance)
	SHADER_PARAMETER(float, FacadeBackWindowChance)
	SHADER_PARAMETER(float, FacadeGroundWindowChance)
	SHADER_PARAMETER(float, FacadeColumnInset)
	SHADER_PARAMETER(float, FacadePlatformDepth)
	SHADER_PARAMETER(float, FacadePlatformMinDrop)
	SHADER_PARAMETER(float, FacadeMaxCorner)
	SHADER_PARAMETER(uint32, FacadeColumnGroup)
	SHADER_PARAMETER(uint32, FacadeColumnEvery)
	SHADER_PARAMETER(uint32, FacadeStairEvery)
	SHADER_PARAMETER(uint32, FacadeOverhangBays)
	SHADER_PARAMETER(uint32, FacadeMinSetbackStoreys)
	SHADER_PARAMETER(FVector4f, FacadePipeOdds)
	SHADER_PARAMETER(FVector4f, FacadePipeSizes)
	SHADER_PARAMETER(FUintVector4, FacadePipeCounts)
END_SHADER_PARAMETER_STRUCT()

// Where the passes after the bank scan find a bank's buildings: its list, the thread each one's first bay is, its stats.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityFacadeBankLists, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeBankList)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeBankFirst)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeBankStats)
END_SHADER_PARAMETER_STRUCT()

// Every building once a write: its bank (the style its walls vote for), its grid rounded to that kit's, its massing, and its box merged
// into its bank's. CityBitmapLayout_Plan.md step 2: a drawn building's massing from its shape (FacadeCells), its bays into the mass cells.
class FCSCityFacadePrepareCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadePrepareCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadePrepareCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, FacadeBanks)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, FacadeMassOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeBankStatsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, FacadeShapesOut)
		SHADER_PARAMETER(uint32, FacadeShapesFirst)
		SHADER_PARAMETER(uint32, FacadeShapesCount)
		SHADER_PARAMETER(uint32, FacadeShapesDrawn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeMassCellsOut)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, FacadeCells)
		SHADER_PARAMETER(uint32, FacadeCellsWords)
		SHADER_PARAMETER(FVector2f, FacadeCellsOffset)
		SHADER_PARAMETER(float, FacadeDrawnStorey)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_SHADER(0)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadePrepareCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadePrepareCS", SF_Compute);

// A thread a bank: its buildings listed, each with the thread its first bay is, and its dispatch.
class FCSCityFacadeBankScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeBankScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeBankScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeBankListRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeBankFirstRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeBankStatsRW)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<uint>, FacadeBankArgs)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_SHADER(7)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeBankScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeBankScanCS", SF_Compute);

// A bank's bays counted: FacadeCellCS as FACADE_PASS_COUNT, dispatched from the bank's arguments.
class FCSCityFacadeCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeBankLists, Lists)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeCounts)
		RDG_BUFFER_ACCESS(FacadeIndirectArgs, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_SHADER(1)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeCellCS", SF_Compute);

class FCSCityFacadeModulesCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeModulesCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeModulesCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeBankLists, Lists)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER(FUintVector4, FacadeSlotIdsLo)
		SHADER_PARAMETER(uint32, FacadeSlotIdsHi)
		SHADER_PARAMETER(FUintVector4, FacadeCapacityLo)
		SHADER_PARAMETER(uint32, FacadeCapacityHi)
		SHADER_PARAMETER(FUintVector4, FacadeRunFirstLo)
		SHADER_PARAMETER(uint32, FacadeRunFirstHi)
		SHADER_PARAMETER(uint32, FacadeCursorBase)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows4)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeRunCursor)
	END_SHADER_PARAMETER_STRUCT()

	// The slots one dispatch writes, as the ground props' (CSCityGpuWrite.h).
	static constexpr int32 SlotsPerPass = CSCity::GpuWriteSlotsPerPass;

	CSCITY_FACADE_SHADER(2)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeModulesCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeCellCS", SF_Compute);

// The attachments' tables (CSCity::FFacadeAttachKit), as the passes that try pieces read them.
BEGIN_SHADER_PARAMETER_STRUCT(FCSCityFacadeAttachTables, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachPiecesF)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachPiecesU)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachTris)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachRegions)
	SHADER_PARAMETER_ARRAY(FUintVector4, AttachSlotRegions, [CSCity::FacadeSlots])
	SHADER_PARAMETER(uint32, AttachNumPieces)
	SHADER_PARAMETER(float, AttachDensity)
END_SHADER_PARAMETER_STRUCT()

// The pieces tried, counted per building (at its index + 1) and per mesh: FacadeAttachCS as FACADE_PASS_COUNT, a bank's bays.
class FCSCityFacadeAttachCountCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachCountCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachCountCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeAttachTables, Tables)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeBankLists, Lists)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeCounts)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachOffsetsRW)
		RDG_BUFFER_ACCESS(FacadeIndirectArgs, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_SHADER(1)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachCountCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachCS", SF_Compute);

// Each building's counted tries made into where its run of candidates starts.
class FCSCityFacadeAttachScanCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachScanCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachScanCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachOffsetsRW)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_SHADER(4)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachScanCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachScanCS", SF_Compute);

// The tries fitted to the walls: the ones that fit are the candidates, in their buildings' runs.
class FCSCityFacadeAttachCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeAttachTables, Tables)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeBankLists, Lists)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachOffsets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachCursor)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, AttachCandF)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint4>, AttachCandU)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachState)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_SHADER(3)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachCS", SF_Compute);

// A round of weighing the candidates whose boxes meet against each other, every bank's at once.
class FCSCityFacadeAttachResolveCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachResolveCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachResolveCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachOffsets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachCursor)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachCandF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachCandU)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachStateIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, AttachStateOut)
		SHADER_PARAMETER(uint32, AttachTotal)
		SHADER_PARAMETER(uint32, AttachFinal)
		SHADER_PARAMETER(float, AttachReach)
	END_SHADER_PARAMETER_STRUCT()

	// Rounds a write runs, as the ground props' (CSCityGpuWrite.h).
	static constexpr int32 Rounds = CSCity::GpuWriteResolveRounds;

	CSCITY_FACADE_SHADER(5)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachResolveCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachResolveCS", SF_Compute);

// A bank's kept candidates' meshes written, up to 5 meshes a run as the modules are.
class FCSCityFacadeAttachWriteCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeAttachWriteCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeAttachWriteCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityFacadeCommon, Common)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, FacadeMass)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachPiecesF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachPiecesU)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AttachCandF)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, AttachCandU)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, AttachState)
		SHADER_PARAMETER(uint32, AttachTotal)
		SHADER_PARAMETER(FUintVector4, FacadeSlotIdsLo)
		SHADER_PARAMETER(uint32, FacadeSlotIdsHi)
		SHADER_PARAMETER(FUintVector4, FacadeCapacityLo)
		SHADER_PARAMETER(uint32, FacadeCapacityHi)
		SHADER_PARAMETER(FUintVector4, FacadeRunFirstLo)
		SHADER_PARAMETER(uint32, FacadeRunFirstHi)
		SHADER_PARAMETER(uint32, FacadeCursorBase)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows4)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, FacadeRunCursor)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_SHADER(6)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeAttachWriteCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeAttachWriteCS", SF_Compute);

// Up to five runs hidden before a write fills them (CityEditGpu C7): what the write leaves of a run draws nothing.
class FCSCityFacadeHideCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityFacadeHideCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityFacadeHideCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FUintVector4, FacadeHideFirstLo)
		SHADER_PARAMETER(uint32, FacadeHideFirstHi)
		SHADER_PARAMETER(FUintVector4, FacadeHideCountLo)
		SHADER_PARAMETER(uint32, FacadeHideCountHi)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows0)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows1)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows3)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWBuffer<float4>, FacadeRows4)
	END_SHADER_PARAMETER_STRUCT()

	CSCITY_FACADE_SHADER(8)
};
IMPLEMENT_GLOBAL_SHADER(FCSCityFacadeHideCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityFacade.usf", "FacadeHideCS", SF_Compute);

namespace CSCity
{
int32 FacadeCornerSlot(ECSCityCornerStyle Style, EFacadeCornerPiece Piece)
{
	if (Style == ECSCityCornerStyle::Auto)
	{
		switch (Piece)
		{
		case EFacadeCornerPiece::Roof: return int32(EFacadeSlot::RoofCorner);
		case EFacadeCornerPiece::Parapet: return int32(EFacadeSlot::ParapetCorner);
		case EFacadeCornerPiece::Plinth: return int32(EFacadeSlot::PlinthCorner);
		default: return int32(EFacadeSlot::Corner);
		}
	}
	return FacadeBaseSlots + (int32(Style) - 1) * 4 + int32(Piece);
}

bool FacadeCornerOfSlot(int32 Slot, ECSCityCornerStyle& OutStyle, EFacadeCornerPiece& OutPiece)
{
	// A corner style's: its four slots after the base slots (FACADE_PIPE ends them).
	if (Slot >= FacadeBaseSlots && Slot < FacadePipeSlot)
	{
		OutStyle = ECSCityCornerStyle(1 + (Slot - FacadeBaseSlots) / 4);
		OutPiece = EFacadeCornerPiece((Slot - FacadeBaseSlots) % 4);
		return true;
	}
	// The kit's own, wherever FacadeCornerSlot puts them.
	for (const EFacadeCornerPiece Piece : { EFacadeCornerPiece::Corner, EFacadeCornerPiece::Roof, EFacadeCornerPiece::Parapet, EFacadeCornerPiece::Plinth })
	{
		if (Slot != FacadeCornerSlot(ECSCityCornerStyle::Auto, Piece)) continue;
		OutStyle = ECSCityCornerStyle::Auto;
		OutPiece = Piece;
		return true;
	}
	return false;
}

FFieldBinding BindField(FRDGBuilder& GraphBuilder, const FFacadeFieldGpu* Field)
{
	FFieldBinding Out;
	static const TArray<uint32> Nothing = { 0u };
	const FRDGBufferSRVRef None = CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, Nothing, TEXT("CSCityField.None"), false, true).SRV;
	Out.Table = None;
	Out.Pages = None;
	Out.Styles = None;
	if (!Field || !Field->Table.IsValid() || !Field->Pages.IsValid()) return Out;
	Out.Table = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Field->Table)));
	Out.Pages = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Field->Pages)));
	Out.Box = FIntVector4(Field->FirstPage.X, Field->FirstPage.Y, Field->TableSize.X, Field->TableSize.Y);
	Out.On = 1;
	if (Field->Styles.IsValid())
	{
		Out.Styles = GraphBuilder.CreateSRV(FRDGBufferSRVDesc(GraphBuilder.RegisterExternalBuffer(Field->Styles)));
		Out.StylesOn = 1;
	}
	return Out;
}

void GrowSlot(FFacadeGpu::FSlot& Slot, uint32 Count)
{
	if (Count == 0)
	{
		Slot = FFacadeGpu::FSlot();
		return;
	}
	if (Slot.Rows.IsValid() && Slot.Capacity >= Count) return;
	// A quarter more and the row the count takes, to 16 rows.
	const uint32 Capacity = Align(Count + Count / 4 + 1, 16u) - 1;
	Slot.Rows = AllocateRows(Capacity);
	Slot.Capacity = Capacity;
}

uint32 CountOffset(uint32 Capacity)
{
	return Capacity * CS_GPU_INSTANCED_ROW_FLOAT4S * uint32(sizeof(FVector4f));
}

TRefCountPtr<FRDGPooledBuffer> AllocateRows(uint32 Capacity)
{
	FRDGBufferDesc RowsDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), (Capacity + 1) * CS_GPU_INSTANCED_ROW_FLOAT4S);
	RowsDesc.Usage |= EBufferUsageFlags::SourceCopy;
	return AllocatePooledBuffer(RowsDesc, TEXT("CSCity.Rows"));
}

FRDGBufferRef CreateCounter(FRDGBuilder& GraphBuilder, const TCHAR* Name)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Counter = GraphBuilder.CreateBuffer(Desc, Name);
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Counter, PF_R32_UINT)), 0u);
	return Counter;
}

void SetCount(FRDGBuilder& GraphBuilder, FRDGBufferRef Rows, uint32 Capacity, uint32 Value)
{
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef One = GraphBuilder.CreateBuffer(Desc, TEXT("CSCity.Count"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(One, PF_R32_UINT)), Value);
	CopyCount(GraphBuilder, Rows, Capacity, One, 0u);
}

void CopyCount(FRDGBuilder& GraphBuilder, FRDGBufferRef Rows, uint32 Capacity, FRDGBufferRef From, uint32 Index)
{
	AddCopyBufferPass(GraphBuilder, Rows, CountOffset(Capacity), From, uint64(Index) * sizeof(uint32), sizeof(uint32));
}

void LandSlot(AActor& Owner, USceneComponent* Parent, const FString& Name, bool bFollowParent, const FVector& Origin, const FBox& Bounds, UStaticMesh* Mesh, uint32 Count, const FFacadeGpu::FSlot& Landed, TObjectPtr<UCSGpuInstancedMeshComponent>& Component,
	const FTransform* ParentAtWrite)
{
	if (Count == 0 || !Mesh)
	{
		if (Component) Component->DestroyComponent();
		Component = nullptr;
		return;
	}
	if (!IsValid(Component))
	{
		// Made at build time, never saved or copied: not duplicated, and not exported with its owner to the text a copy and paste goes
		// through (else the pasted owner gets one as its own, which is saved).
		const FName Unique = MakeUniqueObjectName(&Owner, UCSGpuInstancedMeshComponent::StaticClass(), FName(*Name));
		Component = NewObject<UCSGpuInstancedMeshComponent>(&Owner, Unique, RF_Transient | RF_DuplicateTransient | RF_TextExportTransient);
		if (Parent) Component->SetupAttachment(Parent);
		Component->SetUsingAbsoluteLocation(!bFollowParent);
		Component->SetUsingAbsoluteRotation(!bFollowParent);
		Component->SetUsingAbsoluteScale(true);
		Component->RegisterComponent();
	}
	if (Component->BaseMesh != Mesh) Component->SetBaseMesh(Mesh);
	if (bFollowParent && Parent && ParentAtWrite && Component->GetAttachParent() == Parent)
	{
		// CityLotEdit: where the write put it, unturned, relative to the parent as it was then.
		const FTransform Relative = FTransform(FQuat::Identity, Origin).GetRelativeTransform(*ParentAtWrite);
		if (!Component->GetRelativeLocation().Equals(Relative.GetLocation(), 0.01) || !Component->GetRelativeRotation().Quaternion().Equals(Relative.GetRotation(), 1e-6))
		{
			Component->SetRelativeLocationAndRotation(Relative.GetLocation(), Relative.GetRotation());
		}
	}
	else if (!Component->GetComponentLocation().Equals(Origin, 0.01) || !Component->GetComponentQuat().Equals(FQuat::Identity, 1e-6)) Component->SetWorldLocationAndRotation(Origin, FQuat::Identity);
	FCSGpuInstanceSourceGPU Source;
	Source.PackedInstances = Landed.Rows;
	// The count is in the rows, past the capacity.
	Source.Counter = Landed.Rows;
	Source.CounterOffset = CountOffset(Landed.Capacity);
	Source.Capacity = Landed.Capacity;
	Source.LocalBounds = Bounds.IsValid ? Bounds : FBox(FVector(-100.0), FVector(100.0));
	// Every write lands here and says so.
	Source.bNotifiesChanges = true;
	const FCSGpuInstanceSourceGPU& Held = Component->GetInstanceSourceGPU();
	const bool bSame = Held.PackedInstances == Source.PackedInstances && Held.Counter == Source.Counter && Held.CounterOffset == Source.CounterOffset && Held.Capacity == Source.Capacity && Held.LocalBounds.Equals(Source.LocalBounds) && Held.bNotifiesChanges;
	if (bSame) Component->NotifyInstanceSourceChanged();
	else Component->SetInstanceSourceGPU(Source);
}

// A family's rows on the render thread (CityEditGpu C7): its keys' runs back to back in the order they came (one key: its run is the whole
// buffer), the rows' capacity (past it, the count its component draws by: CountOffset), and a serial that moves whenever the rows are
// another buffer.
struct FFacadeFamilyGpu
{
	TRefCountPtr<FRDGPooledBuffer> Rows;
	uint32 Capacity = 0;
	uint32 Serial = 0;
	TArray<TPair<FIntPoint, uint32>> Runs;
	uint32 Total = 0;
};

// A page's part on the render thread (only that thread looks inside): each family's rows.
class FFacadePageGpu
{
public:
	TMap<int32, FFacadeFamilyGpu> Families;
};

// A family as a write (or a removal) leaves it: its rows, their serial, how many its component draws (one key: what the write counted;
// several: every key's runs), and (one key) the mesh the write had for it.
struct FFacadeFamilyLanded
{
	int32 Family = INDEX_NONE;
	FFacadeGpu::FSlot Rows;
	uint32 Serial = 0;
	uint32 Count = 0;
	TWeakObjectPtr<UStaticMesh> Mesh;
};

// An owner's facade output (CSCityFacade.h, CityEditGpu C7): its keys and their writes, its families (a component each, made the first time
// one lands with rows), and their rows on the render thread. Game thread.
class FFacadePage : public TSharedFromThis<FFacadePage>
{
public:
	explicit FFacadePage(FFacadePageSetup InSetup) : Setup(MoveTemp(InSetup)) {}
	~FFacadePage();

	struct FKey
	{
		// The key's writes: the latest asked for, those on their way.
		TSharedRef<FFacadeGpu> Gpu = MakeShared<FFacadeGpu>();
		// The latest asked for has landed.
		bool bWritten = false;
		// Each bank's box (the page's frame) as its last landed write's prepare pass merged it, and its landed writes (tests).
		TArray<FBox> Bounds;
		uint32 Landings = 0;
	};
	struct FFamily
	{
		int32 Bank = 0;
		int32 Slot = 0;
		// Several keys: the mesh it is of (with the bank and the slot, what it is); one key: the latest write's, given at its landing.
		TWeakObjectPtr<UStaticMesh> Mesh;
		TWeakObjectPtr<UCSGpuInstancedMeshComponent> Component;
		// The rows' serial its component holds.
		uint32 Serial = 0;
	};

	FFacadePageSetup Setup;
	TMap<FIntPoint, FKey> Keys;
	TMap<int32, FFamily> Families;
	int32 NextFamily = 0;
	// One key: the banks its last landed write had (the components' runs, FacadeAllSlots a bank).
	int32 Banks = 0;
	TSharedRef<FFacadePageGpu> Gpu = MakeShared<FFacadePageGpu>();
	// Removals on their way (several keys).
	TSharedRef<FFacadeGpu> Removals = MakeShared<FFacadeGpu>();
	bool bRetired = false;
	bool bReleased = false;
	// CityEditGpu wave 12 N4 (SetFacadePageHidden): its components made hidden (never drawn, not even the frame they are made) until shown.
	bool bHidden = false;

	// The family a bank's slot writes: one key, its (bank, slot), id bank x FacadeAllSlots + slot; several, its (bank, slot, mesh), made
	// the first time it is asked for (none without a mesh). Ids are never given again.
	int32 FamilyFor(int32 Bank, int32 Slot, UStaticMesh* Mesh)
	{
		if (!Setup.bManyKeys)
		{
			const int32 Id = Bank * FacadeAllSlots + Slot;
			FFamily& Family = Families.FindOrAdd(Id);
			Family.Bank = Bank;
			Family.Slot = Slot;
			return Id;
		}
		if (!Mesh) return INDEX_NONE;
		for (const TPair<int32, FFamily>& Pair : Families) if (Pair.Value.Bank == Bank && Pair.Value.Slot == Slot && Pair.Value.Mesh.Get() == Mesh) return Pair.Key;
		const int32 Id = NextFamily++;
		FFamily& Family = Families.Add(Id);
		Family.Bank = Bank;
		Family.Slot = Slot;
		Family.Mesh = Mesh;
		return Id;
	}

	// The components, to their owner: one key, a bank's FacadeAllSlots (null where none); several, every one, in the order they were made.
	void Publish() const
	{
		if (!Setup.OnComponents) return;
		TArray<UCSGpuInstancedMeshComponent*> Out;
		if (!Setup.bManyKeys)
		{
			Out.SetNumZeroed(Banks * FacadeAllSlots);
			for (const TPair<int32, FFamily>& Pair : Families) if (Out.IsValidIndex(Pair.Key)) Out[Pair.Key] = Pair.Value.Component.Get();
		}
		else
		{
			TArray<int32> Ids;
			Families.GetKeys(Ids);
			Ids.Sort();
			for (const int32 Id : Ids) if (UCSGpuInstancedMeshComponent* Component = Families[Id].Component.Get()) Out.Add(Component);
		}
		Setup.OnComponents(Out);
	}

	// Every write on its way comes to nothing.
	void Supersede()
	{
		for (TPair<FIntPoint, FKey>& Pair : Keys) Pair.Value.Gpu->Latest.fetch_add(1, std::memory_order_acq_rel);
	}

	// The rows go on the render thread, after whatever is queued there; writes from now on lay theirs out anew.
	void DropRows()
	{
		ENQUEUE_RENDER_COMMAND(CSCityFacadePageRows)([Old = Gpu](FRHICommandListImmediate&) { Old->Families.Reset(); });
		Gpu = MakeShared<FFacadePageGpu>();
	}

	// Every component destroyed, every key and family forgotten, the rows let go.
	void Clear()
	{
		Supersede();
		for (TPair<int32, FFamily>& Pair : Families) if (UCSGpuInstancedMeshComponent* Component = Pair.Value.Component.Get()) Component->DestroyComponent();
		Families.Reset();
		Keys.Reset();
		Banks = 0;
		DropRows();
		Publish();
	}
};

FFacadePage::~FFacadePage()
{
	// Its components are its owner's (they go with it, or with the network's page tile); its rows go on the render thread.
	Supersede();
	ENQUEUE_RENDER_COMMAND(CSCityFacadePageGone)([Old = Gpu](FRHICommandListImmediate&) { Old->Families.Reset(); });
}

namespace
{
// The groups for Threads threads of a pass of CSCityFacade.usf: 64 a group, in rows of FacadeGroupRow (FacadeThreadIndex), so that no
// dimension is past 65535. None for no threads (whoever dispatches skips those).
FIntVector CSCityFacade_Groups(uint32 Threads)
{
	const uint32 Groups = FMath::DivideAndRoundUp(Threads, 64u);
	return FIntVector(int32(FMath::Min(Groups, FacadeGroupRow)), int32(FMath::Min(FMath::DivideAndRoundUp(Groups, FacadeGroupRow), 65535u)), 1);
}

// A facade family's capacity for Count instances (CityEditGpu A10): rows in steps of 2^k and 1.5 x 2^k from 32, the smallest with a quarter
// more room than Count, less the row the count takes (item 14: within the step, so that rows a whole number of 64 KiB pages take no other);
// what it holds is kept while Count stays between a quarter of it and all of it. A component is given a new source, and on the Nanite path
// a new proxy (its GPU-Scene slots are the capacity), only when its capacity moves; a write of about the same size keeps it.
uint32 CSCityFacade_Capacity(uint32 Held, uint32 Count)
{
	if (Count == 0) return 0;
	if (Held >= Count && uint64(Count) * 4u >= Held) return Held;
	const uint64 Wanted = uint64(Count) + Count / 4u + 1u;
	uint64 Step = 32;
	while (Step < Wanted) Step = (Step & (Step - 1)) == 0 ? Step + Step / 2 : Step / 3 * 4;
	return uint32(FMath::Min<uint64>(Step, MAX_uint32) - 1u);
}

// The box a slot's component is given (CityEditGpu A10), in its space (the write's origin, unturned): what the write's buildings may fill
// (Needed), grown out to a 16 m grid; or the box it holds already while that holds Needed and is no more than a step larger each way.
FBox CSCityFacade_StableBounds(const FBox& Needed, const FBox& Held)
{
	if (!Needed.IsValid) return Needed;
	constexpr double Step = 1600.0;
	const FVector Min(FMath::FloorToDouble(Needed.Min.X / Step), FMath::FloorToDouble(Needed.Min.Y / Step), FMath::FloorToDouble(Needed.Min.Z / Step));
	const FVector Max(FMath::CeilToDouble(Needed.Max.X / Step), FMath::CeilToDouble(Needed.Max.Y / Step), FMath::CeilToDouble(Needed.Max.Z / Step));
	const FBox Snapped(Min * Step, Max * Step);
	if (Held.IsValid && Held.IsInsideOrOn(Needed) && Snapped.ExpandBy(Step).IsInsideOrOn(Held)) return Held;
	return Snapped;
}

// The slots a kit with bPlacedByOrigin places by their mesh's origin: the outer corners' pieces (the kit's own and each corner
// style's, all but the roof's), the parapet and the plinth, which may stand out of the walls.
bool CSCityFacade_ByOrigin(int32 Slot)
{
	ECSCityCornerStyle Style = ECSCityCornerStyle::Auto;
	EFacadeCornerPiece Piece = EFacadeCornerPiece::Corner;
	if (FacadeCornerOfSlot(Slot, Style, Piece)) return Piece != EFacadeCornerPiece::Roof;
	const EFacadeSlot Kind = EFacadeSlot(Slot);
	return Slot < FacadeBaseSlots && (Kind == EFacadeSlot::Parapet || Kind == EFacadeSlot::Plinth);
}

// How far a corner piece reaches along the wall it starts and into the building: placed by its origin, what of its box lies past the
// origin that way (what stands out of the walls does not count); else its box's size.
FVector2D CSCityFacade_CornerReach(const FFacadeKitShape& Shape, int32 Slot)
{
	const FBox& Box = Shape.Bounds[Slot];
	if (Shape.bPlacedByOrigin && CSCityFacade_ByOrigin(Slot)) return FVector2D(FMath::Max(Box.Max.X, 0.0), FMath::Max(-Box.Min.Y, 0.0));
	return FVector2D(Box.GetSize().X, Box.GetSize().Y);
}

// What the passes take: the kit's numbers.
struct FCSCityFacadeConstants
{
	FVector4f SlotMin[FacadeSlots];
	// .w: 0 without a mesh, 1 with one, 2 with one placed by its origin (the kit's bPlacedByOrigin, CSCityFacade_ByOrigin).
	FVector4f SlotSize[FacadeSlots];
	FVector4f ShapeWeights;
	FVector4f Chances;
	float Storey, Ground, Parapet, PlinthSink, WindowChance, SideWindowChance, BackWindowChance, GroundWindowChance, ColumnInset, PlatformDepth, PlatformMinDrop, MaxCorner;
	uint32 ColumnGroup, ColumnEvery, StairEvery, OverhangBays, MinSetbackStoreys;
	// The pipes (all 0 without them): a wall's odds, a branch's, to the top's, from the base's; the main and thin diameters, a branch's
	// height, the brackets' spacing; thin ones at most, a branch's bays at most.
	FVector4f PipeOdds = FVector4f::Zero();
	FVector4f PipeSizes = FVector4f::Zero();
	FUintVector4 PipeCounts = FUintVector4(0u, 0u, 0u, 0u);
};

FCSCityFacadeConstants CSCityFacade_Constants(const FFacadeKitShape& Shape)
{
	FCSCityFacadeConstants Out;
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		const FBox& Box = Shape.Bounds[Slot];
		const bool bHas = Shape.bHas[Slot];
		// A kit put together by hand may leave a slot's box out: the counts do not need it.
		const bool bBox = bHas && Box.IsValid;
		const float Kind = !bHas ? 0.0f : bBox && Shape.bPlacedByOrigin && CSCityFacade_ByOrigin(Slot) ? 2.0f : 1.0f;
		Out.SlotMin[Slot] = bBox ? FVector4f(FVector3f(Box.Min), float(Shape.Turns[Slot])) : FVector4f::Zero();
		Out.SlotSize[Slot] = bBox ? FVector4f(FVector3f(Box.GetSize()), Kind) : FVector4f(1.0f, 1.0f, 1.0f, Kind);
	}
	// The widest corner piece any style has, as the passes take its width and depth from its box (FacadeSlotReach): how far round a
	// corner its roof tiles are looked for.
	double Widest = 0.0;
	for (int32 Style = 0; Style <= FacadeCornerStyles; Style++)
	{
		const int32 Slot = FacadeCornerSlot(ECSCityCornerStyle(Style), EFacadeCornerPiece::Corner);
		if (!Shape.bHas[Slot]) continue;
		const FVector2D Reach = Shape.Bounds[Slot].IsValid ? CSCityFacade_CornerReach(Shape, Slot) : FVector2D(1.0, 1.0);
		Widest = FMath::Max3(Widest, Reach.X, Reach.Y);
	}
	Out.MaxCorner = float(Widest);
	Out.ShapeWeights = FVector4f(Shape.ShapeWeights[0], Shape.ShapeWeights[1], Shape.ShapeWeights[2], Shape.ShapeWeights[3]);
	Out.Chances = FVector4f(Shape.ShapeWeights[4], Shape.SetbackChance, Shape.PodiumChance, Shape.OverhangChance);
	Out.Storey = float(Shape.Storey);
	Out.Ground = float(Shape.GroundHeight());
	Out.Parapet = float(Shape.Parapet);
	Out.PlinthSink = float(Shape.PlinthSink);
	Out.WindowChance = float(Shape.WindowChance);
	Out.SideWindowChance = float(Shape.SideWindowChance);
	Out.BackWindowChance = float(Shape.BackWindowChance);
	Out.GroundWindowChance = float(Shape.GroundWindowChance);
	Out.ColumnInset = float(Shape.ColumnInset);
	Out.PlatformDepth = float(Shape.PlatformDepth);
	Out.PlatformMinDrop = float(Shape.PlatformMinDrop);
	Out.ColumnGroup = uint32(Shape.ColumnGroup);
	Out.ColumnEvery = uint32(FMath::Max(Shape.ColumnEvery, 1));
	Out.StairEvery = uint32(FMath::Max(Shape.StairEvery, 1));
	Out.OverhangBays = uint32(FMath::Max(Shape.OverhangBays, 1));
	Out.MinSetbackStoreys = uint32(Shape.MinSetbackStoreys);
	if (Shape.HasPipes())
	{
		Out.PipeOdds = FVector4f(Shape.PipeChance, Shape.PipeBranchChance, Shape.PipeFullHeightChance, Shape.PipeFromBaseChance);
		Out.PipeSizes = FVector4f(float(Shape.PipeDiameter), float(Shape.PipeThinDiameter), float(Shape.PipeBranchHeight), float(Shape.PipeBracketEvery));
		Out.PipeCounts = FUintVector4(uint32(FMath::Clamp(Shape.PipeCompanions, 0, 2)), uint32(FMath::Clamp(Shape.PipeBranchBays, 1, 8)), 0u, 0u);
	}
	return Out;
}

// A corner style's piece's width along the walls in a bank's constants, as the passes take it (CSCityFacade.usf's FacadeStyleWidth,
// FacadeSlotReach's .x: the box's size, or for one placed by its origin what of it lies inside past the origin), in float as they have it:
// 0 without a piece, and for the plain corner (FacadePlainCorner: its pieces lie past the corner styles', FacadeHas) or any style past it.
float CSCityFacade_CornerWidth(const FCSCityFacadeConstants& Constants, int32 Style)
{
	if (Style < 0 || Style > FacadeCornerStyles) return 0.0f;
	const int32 Slot = FacadeCornerSlot(ECSCityCornerStyle(Style), EFacadeCornerPiece::Corner);
	const FVector4f& Size = Constants.SlotSize[Slot];
	if (Size.W <= 0.5f) return 0.0f;
	const float Along = FMath::Max(Size.X, 1e-3f);
	return Size.W > 1.5f ? FMath::Max(Constants.SlotMin[Slot].X + Along, 1e-3f) : Along;
}

// What the prepare pass takes of a bank's kit (FacadeBankRows rows: CSCityFacade.usf's FacadeLoadBank), the same numbers the cell passes
// get from the bank's constants: its bays, storeys and parapet; its footprint weights and stacking odds; its plinth's sink and how far its
// modules stand out of the walls, its least storeys for a setback and an overhang's bays; which of the slots the massing and the box ask
// about it has, how wide its own corner piece is, and how deep the deepest piece it hangs under a floor is (CityEditGpu item 15: what the
// room under an overhang is short of its floor, CSCityLotShape.ush's LOT_SHAPE_OVERHANG); how wide each corner style's is
// (CSCityFacade_CornerWidth, from its Constants).
void CSCityFacade_BankRows(const FFacadeKitShape& Shape, const FCSCityFacadeConstants& Constants, TArray<FVector4f>& Out)
{
	// Each slot asked about by its bit (CSCityFacadeShared.ush's MASS_HAS_*).
	auto Bit = [&Shape](EFacadeSlot Slot, uint32 Value) { return Shape.bHas[int32(Slot)] ? Value : 0u; };
	const uint32 Has = Bit(EFacadeSlot::Wall, MASS_HAS_WALL) | Bit(EFacadeSlot::Window, MASS_HAS_WINDOW) | Bit(EFacadeSlot::Door, MASS_HAS_DOOR)
		| Bit(EFacadeSlot::GroundWall, MASS_HAS_GROUND_WALL) | Bit(EFacadeSlot::GroundWindow, MASS_HAS_GROUND_WINDOW) | Bit(EFacadeSlot::Platform, MASS_HAS_PLATFORM);
	const double Expand = 200.0 + (Shape.Attach.IsOn() ? double(Shape.Attach.Reach) : 0.0);
	// Under a floor standing out over the tier below hang its soffit tiles, else its roof tiles (CSCityFacade.usf's UnderSlot), and at an
	// outer corner a corner style's roof piece (FacadeTiles), each from the floor by its own height: the deepest of those it has, 0 with none.
	auto Hangs = [&Constants](int32 Slot) { return Constants.SlotSize[Slot].W > 0.5f; };
	const int32 Under = Hangs(int32(EFacadeSlot::Soffit)) ? int32(EFacadeSlot::Soffit) : int32(EFacadeSlot::Roof);
	float UnderDepth = 0.0f;
	if (Hangs(Under))
	{
		UnderDepth = Constants.SlotSize[Under].Z;
		for (int32 Style = 0; Style <= FacadeCornerStyles; Style++)
		{
			const int32 Slot = FacadeCornerSlot(ECSCityCornerStyle(Style), EFacadeCornerPiece::Roof);
			if (Hangs(Slot)) UnderDepth = FMath::Max(UnderDepth, Constants.SlotSize[Slot].Z);
		}
	}
	Out.Add(FVector4f(float(Shape.Bay), float(Shape.Storey), float(Shape.GroundHeight()), float(Shape.Parapet)));
	Out.Add(FVector4f(Shape.ShapeWeights[0], Shape.ShapeWeights[1], Shape.ShapeWeights[2], Shape.ShapeWeights[3]));
	Out.Add(FVector4f(Shape.ShapeWeights[4], Shape.SetbackChance, Shape.PodiumChance, Shape.OverhangChance));
	Out.Add(FVector4f(float(Shape.PlinthSink), float(Expand), FMath::AsFloat(uint32(Shape.MinSetbackStoreys)), FMath::AsFloat(uint32(FMath::Max(Shape.OverhangBays, 1)))));
	Out.Add(FVector4f(FMath::AsFloat(Has), CSCityFacade_CornerWidth(Constants, 0), UnderDepth, 0.0f));
	Out.Add(FVector4f(CSCityFacade_CornerWidth(Constants, 1), CSCityFacade_CornerWidth(Constants, 2), CSCityFacade_CornerWidth(Constants, 3), CSCityFacade_CornerWidth(Constants, 4)));
}

// A float back from FacadeOrdered (CSCityFacade.usf): the uint that orders as the float does.
float CSCityFacade_Unordered(uint32 Ordered)
{
	return FMath::AsFloat((Ordered & 0x80000000u) != 0u ? Ordered & 0x7FFFFFFFu : ~Ordered);
}

// A bank's attachment tables on the GPU: uploaded with the count graph, kept for the modules graph.
struct FCSCityFacadeAttachBuffers
{
	TRefCountPtr<FRDGPooledBuffer> PiecesF;
	TRefCountPtr<FRDGPooledBuffer> PiecesU;
	TRefCountPtr<FRDGPooledBuffer> Tris;
	TRefCountPtr<FRDGPooledBuffer> Regions;
};

// One write, every bank of it, from the game thread to the render thread and back (CityEditGpu B6, CSCityFacade.h): the buildings go up
// once; the prepare pass votes, rounds and draws each one's massing once, and merges its box into its bank's; the bank scan lists each
// bank's buildings; then each bank runs its own buildings' bays only. One readback brings every bank's counts and box.
struct FFacadeJob : public FGpuWrite
{
	virtual void Look(FRHICommandListImmediate& RHICmdList) override;
	virtual void Land() override;

	// The buildings with a box, relative to Origin (CSCityFacade_Inputs).
	TArray<FVector4f> BuildingsF;
	TArray<FUintVector4> BuildingsU;
	FVector Origin = FVector::ZeroVector;
	TSharedPtr<FFacadeFieldGpu> Field;
	// Its banks' kits (held while it is), their numbers for the cell passes, and the prepare pass's table of them.
	TArray<TSharedRef<const FFacadeKitTables>> Kits;
	TArray<FCSCityFacadeConstants> Constants;
	TArray<FVector4f> BankRows;
	bool bReadMass = false;
	// CityEditGpu item 15: where its prepare pass writes the ground floors of its first buildings (no pool: nowhere).
	FFacadeShapesOut Shapes;
	// CityBitmapLayout_Plan.md step 2: where its drawn buildings' shapes are, and how many of its buildings are drawn (CSCityFacade_Inputs: each
	// one's index among them + 1 in its asked word, its shape in its BuildingsU's w).
	FFacadeCellsIn CellsIn;
	uint32 NumDrawn = 0;
	// Tests: the bank whose modules and attachments are read back (INDEX_NONE: none).
	int32 ReadBank = INDEX_NONE;

	int32 NumBuildings() const { return BuildingsU.Num(); }
	int32 NumBanks() const { return Kits.Num(); }
	const FFacadeAttachKit& Attach(int32 Bank) const { return Kits[Bank]->Shape.Attach; }
	bool HasAttach(int32 Bank) const { return Attach(Bank).IsOn(); }
	void SetBanks(TConstArrayView<TSharedRef<const FFacadeKitTables>> InKits)
	{
		Kits.Append(InKits.GetData(), InKits.Num());
		for (const TSharedRef<const FFacadeKitTables>& Kit : Kits)
		{
			Constants.Add(CSCityFacade_Constants(Kit->Shape));
			CSCityFacade_BankRows(Kit->Shape, Constants.Last(), BankRows);
		}
	}

	// Render thread, until it lands: what the count graph leaves the modules graph.
	TRefCountPtr<FRDGPooledBuffer> BuildingsFBuffer;
	TRefCountPtr<FRDGPooledBuffer> BuildingsUBuffer;
	TRefCountPtr<FRDGPooledBuffer> MassBuffer;
	TRefCountPtr<FRDGPooledBuffer> MassCellsBuffer;
	TRefCountPtr<FRDGPooledBuffer> BankList;
	TRefCountPtr<FRDGPooledBuffer> BankFirst;
	TRefCountPtr<FRDGPooledBuffer> BankStats;
	TRefCountPtr<FRDGPooledBuffer> AttachOffsets;
	TArray<FCSCityFacadeAttachBuffers> AttachBuffers;
	// What came back: each bank's (FacadeAllSlots modules and attachment meshes' candidates at most, its buildings, threads, box), the
	// tries in all, the massing (bReadMass; the drawn buildings' bays with it), and the counts each bank's components land with (an attachment
	// mesh's 0 unless they ran).
	FRHIGPUBufferReadback* CountsReadback = nullptr;
	FRHIGPUBufferReadback* MassReadback = nullptr;
	FRHIGPUBufferReadback* MassCellsReadback = nullptr;
	TArray<FFacadeBankResult> Results;
	uint32 AttachTotal = 0;
	TArray<FUintVector4> Mass;
	TArray<uint32> MassCells;
	TArray<uint32> LandCounts;
	// The page it writes into (CityEditGpu C7): its key there, the family of each bank's slot (INDEX_NONE: none, several keys and no mesh),
	// and the page's rows on the render thread; what the modules graph left each family it touched.
	TWeakPtr<FFacadePage> Page;
	TSharedPtr<FFacadePageGpu> PageGpu;
	FIntPoint Key = FIntPoint::ZeroValue;
	bool bManyKeys = false;
	// CityLotEdit: a page whose components follow their parent: where the parent was when the write was asked for (LandSlot).
	TOptional<FTransform> ParentAtWrite;
	TArray<int32> FamilyIds;
	TArray<FFacadeFamilyLanded> FamiliesLanded;
	bool bModulesRan = false;
	// Tests (ReadBank): its modules' rows, the candidates and their final states, the cursors (the instances written to its attachment
	// meshes).
	FRHIGPUBufferReadback* RowsReadback[FacadeSlots] = {};
	FRHIGPUBufferReadback* AttachReadback[3] = {};
	FRHIGPUBufferReadback* CursorReadback = nullptr;
	TArray<FVector4f> Rows[FacadeSlots];
	TArray<FVector4f> AttachCandF;
	TArray<FUintVector4> AttachCandU;
	TArray<uint32> AttachState;
	uint32 AttachWritten[FacadeAttachSlots] = {};

	// Game thread, where it lands: each bank's slots' meshes (FacadeAllSlots a bank), and who wants the massing.
	TArray<TWeakObjectPtr<UStaticMesh>> Meshes;
	TFunction<void(TConstArrayView<FFacadeMassing>)> OnMassing;

	virtual ~FFacadeJob() override
	{
		TArray<FRHIGPUBufferReadback*> Readbacks;
		if (CountsReadback) Readbacks.Add(CountsReadback);
		if (MassReadback) Readbacks.Add(MassReadback);
		if (MassCellsReadback) Readbacks.Add(MassCellsReadback);
		if (CursorReadback) Readbacks.Add(CursorReadback);
		for (FRHIGPUBufferReadback* Readback : RowsReadback) if (Readback) Readbacks.Add(Readback);
		for (FRHIGPUBufferReadback* Readback : AttachReadback) if (Readback) Readbacks.Add(Readback);
		TArray<TRefCountPtr<FRDGPooledBuffer>> Buffers = { MoveTemp(BuildingsFBuffer), MoveTemp(BuildingsUBuffer), MoveTemp(MassBuffer), MoveTemp(MassCellsBuffer), MoveTemp(BankList), MoveTemp(BankFirst), MoveTemp(BankStats), MoveTemp(AttachOffsets) };
		for (FCSCityFacadeAttachBuffers& Bank : AttachBuffers) for (TRefCountPtr<FRDGPooledBuffer>* Buffer : { &Bank.PiecesF, &Bank.PiecesU, &Bank.Tris, &Bank.Regions }) Buffers.Add(MoveTemp(*Buffer));
		Buffers.RemoveAll([](const TRefCountPtr<FRDGPooledBuffer>& Buffer) { return !Buffer.IsValid(); });
		if (Readbacks.Num() == 0 && Buffers.Num() == 0) return;
		// The readbacks and the buffers the two graphs share go on the render thread.
		ENQUEUE_RENDER_COMMAND(CSCityFacadeReadbacks)([Readbacks = MoveTemp(Readbacks), Buffers = MoveTemp(Buffers)](FRHICommandListImmediate&) mutable
		{
			for (FRHIGPUBufferReadback* Readback : Readbacks) delete Readback;
			Buffers.Reset();
		});
	}
};

// The write's buffers as one graph has them.
struct FCSCityFacadeInputs
{
	FRDGBufferSRVRef BuildingsF = nullptr;
	FRDGBufferSRVRef BuildingsU = nullptr;
	FFieldBinding Field;
	// CityBitmapLayout_Plan.md step 2: the drawn buildings' bays, once the prepare pass has written them.
	FRDGBufferSRVRef MassCells = nullptr;
};

// The words of a write's mass cells: FacadeDrawnWords a drawn building (one, never read, with none).
uint32 CSCityFacade_MassCellsWords(const FFacadeJob& Job)
{
	return Job.NumDrawn > 0u ? Job.NumDrawn * FacadeDrawnWords : 1u;
}

// What every pass reads, as Bank's passes read it: the buildings, the field and that bank's kit's numbers.
void CSCityFacade_Common(const FFacadeJob& Job, const FCSCityFacadeInputs& In, int32 Bank, FCSCityFacadeCommon& Out)
{
	Out.FacadeBuildingsF = In.BuildingsF;
	Out.FacadeBuildingsU = In.BuildingsU;
	Out.FacadeMassCells = In.MassCells;
	Out.FacadeFieldTable = In.Field.Table;
	Out.FacadeFieldPages = In.Field.Pages;
	Out.FacadeFieldStyles = In.Field.Styles;
	Out.FacadeFieldBox = In.Field.Box;
	Out.FacadeFieldOn = In.Field.On;
	Out.FacadeFieldStylesOn = In.Field.StylesOn;
	Out.FacadeBank = uint32(Bank);
	Out.FacadeNumBanks = uint32(Job.NumBanks());
	Out.FacadeStyleKits = uint32(Job.NumBanks() - 1);
	Out.FacadeCountsBase = uint32(Bank * (FacadeAllSlots + 1));
	Out.FacadeOrigin = FVector4f(FVector3f(Job.Origin), 0.0f);
	Out.FacadeNumBuildings = uint32(Job.NumBuildings());
	const FCSCityFacadeConstants& C = Job.Constants[Bank];
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		Out.FacadeSlotMin[Slot] = C.SlotMin[Slot];
		Out.FacadeSlotSize[Slot] = C.SlotSize[Slot];
	}
	Out.FacadeShapeWeights = C.ShapeWeights;
	Out.FacadeChances = C.Chances;
	Out.FacadeStorey = C.Storey;
	Out.FacadeGround = C.Ground;
	Out.FacadeParapet = C.Parapet;
	Out.FacadePlinthSink = C.PlinthSink;
	Out.FacadeWindowChance = C.WindowChance;
	Out.FacadeSideWindowChance = C.SideWindowChance;
	Out.FacadeBackWindowChance = C.BackWindowChance;
	Out.FacadeGroundWindowChance = C.GroundWindowChance;
	Out.FacadeColumnInset = C.ColumnInset;
	Out.FacadePlatformDepth = C.PlatformDepth;
	Out.FacadePlatformMinDrop = C.PlatformMinDrop;
	Out.FacadeMaxCorner = C.MaxCorner;
	Out.FacadeColumnGroup = C.ColumnGroup;
	Out.FacadeColumnEvery = C.ColumnEvery;
	Out.FacadeStairEvery = C.StairEvery;
	Out.FacadeOverhangBays = C.OverhangBays;
	Out.FacadeMinSetbackStoreys = C.MinSetbackStoreys;
	Out.FacadePipeOdds = C.PipeOdds;
	Out.FacadePipeSizes = C.PipeSizes;
	Out.FacadePipeCounts = C.PipeCounts;
}

// What the passes that try pieces read of a bank's attachments: its tables (as this graph has them) and its numbers.
void CSCityFacade_AttachTables(FRDGBuilder& GraphBuilder, const FFacadeAttachKit& Attach, FRDGBufferRef PiecesF, FRDGBufferRef PiecesU, FRDGBufferRef Tris, FRDGBufferRef Regions, FCSCityFacadeAttachTables& Out)
{
	Out.AttachPiecesF = GraphBuilder.CreateSRV(PiecesF);
	Out.AttachPiecesU = GraphBuilder.CreateSRV(PiecesU);
	Out.AttachTris = GraphBuilder.CreateSRV(Tris);
	Out.AttachRegions = GraphBuilder.CreateSRV(Regions);
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++) Out.AttachSlotRegions[Slot] = Attach.SlotRegions[Slot];
	Out.AttachNumPieces = uint32(Attach.PiecesU.Num());
	Out.AttachDensity = Attach.Density;
}

// Tests: the times a prepare pass was run (once a write, whatever its banks).
std::atomic<int64> GCSCityFacade_Prepares { 0 };

// The prepare pass: every building's bank, grid, massing and box into Mass and Stats, and (CityEditGpu item 15) the ground floors Job.Shapes
// asks for into its pool (grown to hold them first). CityBitmapLayout_Plan.md step 2: a drawn building's bays into MassCells, from its shape
// in Job.CellsIn's pool (none there: every building put together as ever), and its ground floor's masks after the ground floors.
void CSCityFacade_AddPrepare(FRDGBuilder& GraphBuilder, const FFacadeJob& Job, const FCSCityFacadeInputs& In, FRDGBufferSRVRef BankRows, FRDGBufferRef Mass, FRDGBufferRef Stats,
	FRDGBufferRef MassCells)
{
	const uint32 Buildings = uint32(Job.NumBuildings());
	FCSCityFacadePrepareCS::FParameters* Prepare = GraphBuilder.AllocParameters<FCSCityFacadePrepareCS::FParameters>();
	CSCityFacade_Common(Job, In, 0, Prepare->Common);
	Prepare->Common.FacadeMassCells = nullptr;
	Prepare->FacadeBanks = BankRows;
	Prepare->FacadeMassOut = GraphBuilder.CreateUAV(Mass);
	Prepare->FacadeBankStatsRW = GraphBuilder.CreateUAV(Stats);
	const uint32 Shapes = Job.Shapes.Pool ? FMath::Min(Job.Shapes.Count, Buildings) : 0u;
	const uint32 Drawn = Shapes > 0u ? FMath::Min(Job.Shapes.Drawn, Job.NumDrawn) : 0u;
	const FRDGBufferRef ShapesOut = Shapes > 0u ? Job.Shapes.Pool->Ensure(GraphBuilder, Job.Shapes.First + Shapes + Drawn * FacadeShapeMaskRows)
		: GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), 1), TEXT("CSCityFacade.NoShapes"));
	Prepare->FacadeShapesOut = GraphBuilder.CreateUAV(ShapesOut);
	Prepare->FacadeShapesFirst = Job.Shapes.First;
	Prepare->FacadeShapesCount = Shapes;
	Prepare->FacadeShapesDrawn = Drawn;
	Prepare->FacadeMassCellsOut = GraphBuilder.CreateUAV(MassCells);
	TRefCountPtr<FRDGPooledBuffer> Cells;
	uint32 CellsWords = 0u;
	const bool bCells = Job.NumDrawn > 0u && Job.CellsIn.IsOn() && Job.CellsIn.Get(Cells, CellsWords) && Cells.IsValid() && CellsWords > 0u;
	static const TArray<uint32> NoCells = { 0u };
	Prepare->FacadeCells = bCells ? GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Cells, TEXT("CSCityFacade.Cells")))
		: CSHelper::CreateUploadedStructuredBuffer<uint32>(GraphBuilder, NoCells, TEXT("CSCityFacade.NoCells"), false, true).SRV;
	Prepare->FacadeCellsWords = bCells ? CellsWords : 0u;
	// What a point relative to the write's origin is relative to the shapes' (in double: both may lie far from the world's).
	Prepare->FacadeCellsOffset = FVector2f(FVector2D(Job.Origin) - Job.CellsIn.Origin);
	Prepare->FacadeDrawnStorey = float(Job.CellsIn.Storey);
	TShaderMapRef<FCSCityFacadePrepareCS> PrepareShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.Prepare"), PrepareShader, Prepare, CSCityFacade_Groups(Buildings));
}

// CityEditGpu item 15: a write's prepare pass alone, for the ground floors it writes (Job.Shapes); nothing comes back.
void CSCityFacade_RunShapes(FRHICommandListImmediate& RHICmdList, const FFacadeJob& Job)
{
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.Shapes"));
	const FRDGBufferRef BuildingsF = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Job.BuildingsF, TEXT("CSCityFacade.BuildingsF"), false, true).Buffer;
	const FRDGBufferRef BuildingsU = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Job.BuildingsU, TEXT("CSCityFacade.BuildingsU"), false, true).Buffer;
	const FRDGBufferSRVRef BankRows = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Job.BankRows, TEXT("CSCityFacade.Banks"), false, true).SRV;
	const FRDGBufferRef Mass = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), uint32(Job.NumBuildings()) * 4u), TEXT("CSCityFacade.Mass"));
	const FRDGBufferRef Stats = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(Job.NumBanks()) * FacadeBankStatWords), TEXT("CSCityFacade.BankStats"));
	const FRDGBufferRef MassCells = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityFacade_MassCellsWords(Job)), TEXT("CSCityFacade.MassCells"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Stats), 0u);
	FCSCityFacadeInputs In;
	In.BuildingsF = GraphBuilder.CreateSRV(BuildingsF);
	In.BuildingsU = GraphBuilder.CreateSRV(BuildingsU);
	In.Field = BindField(GraphBuilder, Job.Field.Get());
	CSCityFacade_AddPrepare(GraphBuilder, Job, In, BankRows, Mass, Stats, MassCells);
	GraphBuilder.Execute();
}

// The count graph: the buildings up once; the prepare pass (each building's bank, grid, massing and box); the bank scan; each bank's
// bays counted, and their attachments' tries, dispatched from the bank's own arguments; the tries made into runs. What comes back, in
// one readback: each bank's counts (FacadeAllSlots + 1: modules a slot, candidates an attachment mesh may get, the tries), then each
// bank's stats (its buildings, threads, box). What the modules graph takes is kept.
void CSCityFacade_RunCount(FRHICommandListImmediate& RHICmdList, FFacadeJob& Job)
{
	GCSCityFacade_Prepares.fetch_add(1, std::memory_order_relaxed);
	const uint32 Buildings = uint32(Job.NumBuildings());
	const uint32 Banks = uint32(Job.NumBanks());
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.Count"));
	const FRDGBufferRef BuildingsF = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Job.BuildingsF, TEXT("CSCityFacade.BuildingsF"), false, true).Buffer;
	const FRDGBufferRef BuildingsU = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Job.BuildingsU, TEXT("CSCityFacade.BuildingsU"), false, true).Buffer;
	const FRDGBufferSRVRef BankRows = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Job.BankRows, TEXT("CSCityFacade.Banks"), false, true).SRV;
	FRDGBufferDesc MassDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Buildings * 4u);
	MassDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Mass = GraphBuilder.CreateBuffer(MassDesc, TEXT("CSCityFacade.Mass"));
	FRDGBufferDesc MassCellsDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CSCityFacade_MassCellsWords(Job));
	MassCellsDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef MassCells = GraphBuilder.CreateBuffer(MassCellsDesc, TEXT("CSCityFacade.MassCells"));
	FRDGBufferDesc StatsDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Banks * FacadeBankStatWords);
	StatsDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Stats = GraphBuilder.CreateBuffer(StatsDesc, TEXT("CSCityFacade.BankStats"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Stats), 0u);
	const FRDGBufferRef List = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Banks * Buildings), TEXT("CSCityFacade.BankList"));
	const FRDGBufferRef First = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Banks * Buildings), TEXT("CSCityFacade.BankFirst"));
	const FRDGBufferRef Args = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateIndirectDesc<FRHIDispatchIndirectParameters>(Banks), TEXT("CSCityFacade.BankArgs"));
	FCSCityFacadeInputs In;
	In.BuildingsF = GraphBuilder.CreateSRV(BuildingsF);
	In.BuildingsU = GraphBuilder.CreateSRV(BuildingsU);
	In.Field = BindField(GraphBuilder, Job.Field.Get());

	// Every building's bank, grid, massing and box (and the ground floors asked for); the passes after it read the drawn buildings' bays.
	CSCityFacade_AddPrepare(GraphBuilder, Job, In, BankRows, Mass, Stats, MassCells);
	In.MassCells = GraphBuilder.CreateSRV(MassCells);

	// Each bank's buildings listed, with the thread each one's first bay is, and its dispatch.
	FCSCityFacadeBankScanCS::FParameters* Scan = GraphBuilder.AllocParameters<FCSCityFacadeBankScanCS::FParameters>();
	CSCityFacade_Common(Job, In, 0, Scan->Common);
	Scan->FacadeMass = GraphBuilder.CreateSRV(Mass);
	Scan->FacadeBankListRW = GraphBuilder.CreateUAV(List);
	Scan->FacadeBankFirstRW = GraphBuilder.CreateUAV(First);
	Scan->FacadeBankStatsRW = GraphBuilder.CreateUAV(Stats);
	Scan->FacadeBankArgs = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Args, PF_R32_UINT));
	TShaderMapRef<FCSCityFacadeBankScanCS> ScanShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.BankScan"), ScanShader, Scan, FComputeShaderUtils::GetGroupCount(int32(Banks), 64));

	FCSCityFacadeBankLists Lists;
	Lists.FacadeBankList = GraphBuilder.CreateSRV(List);
	Lists.FacadeBankFirst = GraphBuilder.CreateSRV(First);
	Lists.FacadeBankStats = GraphBuilder.CreateSRV(Stats);
	const uint32 CountWords = Banks * uint32(FacadeAllSlots + 1);
	FRDGBufferDesc CountsDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CountWords);
	CountsDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Counts = GraphBuilder.CreateBuffer(CountsDesc, TEXT("CSCityFacade.Counts"));
	const FRDGBufferUAVRef CountsUAV = GraphBuilder.CreateUAV(Counts);
	AddClearUAVPass(GraphBuilder, CountsUAV, 0u);
	bool bAttach = false;
	for (uint32 Bank = 0; Bank < Banks; Bank++) bAttach |= Job.HasAttach(int32(Bank));
	FRDGBufferRef Offsets = nullptr;
	FRDGBufferUAVRef OffsetsUAV = nullptr;
	if (bAttach)
	{
		Offsets = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Buildings + 1u), TEXT("CSCityFacade.AttachOffsets"));
		OffsetsUAV = GraphBuilder.CreateUAV(Offsets);
		AddClearUAVPass(GraphBuilder, OffsetsUAV, 0u);
	}
	Job.AttachBuffers.SetNum(int32(Banks));
	TShaderMapRef<FCSCityFacadeCountCS> CountShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	TShaderMapRef<FCSCityFacadeAttachCountCS> AttachCountShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	for (uint32 Bank = 0; Bank < Banks; Bank++)
	{
		const uint32 ArgsOffset = Bank * sizeof(FRHIDispatchIndirectParameters);
		FCSCityFacadeCountCS::FParameters* Count = GraphBuilder.AllocParameters<FCSCityFacadeCountCS::FParameters>();
		CSCityFacade_Common(Job, In, int32(Bank), Count->Common);
		Count->Lists = Lists;
		Count->FacadeMass = GraphBuilder.CreateSRV(Mass);
		Count->FacadeCounts = CountsUAV;
		Count->FacadeIndirectArgs = Args;
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.Count bank %u", Bank), CountShader, Count, Args, ArgsOffset);
		if (!Job.HasAttach(int32(Bank))) continue;
		// The bank's attachment tables, up once for both graphs.
		const FFacadeAttachKit& Attach = Job.Attach(int32(Bank));
		const FRDGBufferRef PiecesF = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Attach.PiecesF, TEXT("CSCityFacade.AttachPiecesF"), false, true).Buffer;
		const FRDGBufferRef PiecesU = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Attach.PiecesU, TEXT("CSCityFacade.AttachPiecesU"), false, true).Buffer;
		const FRDGBufferRef Tris = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Attach.Tris, TEXT("CSCityFacade.AttachTris"), false, true).Buffer;
		const FRDGBufferRef Regions = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, Attach.Regions, TEXT("CSCityFacade.AttachRegions"), false, true).Buffer;
		FCSCityFacadeAttachBuffers& Kept = Job.AttachBuffers[int32(Bank)];
		GraphBuilder.QueueBufferExtraction(PiecesF, &Kept.PiecesF, ERHIAccess::SRVMask);
		GraphBuilder.QueueBufferExtraction(PiecesU, &Kept.PiecesU, ERHIAccess::SRVMask);
		GraphBuilder.QueueBufferExtraction(Tris, &Kept.Tris, ERHIAccess::SRVMask);
		GraphBuilder.QueueBufferExtraction(Regions, &Kept.Regions, ERHIAccess::SRVMask);
		FCSCityFacadeAttachCountCS::FParameters* Tries = GraphBuilder.AllocParameters<FCSCityFacadeAttachCountCS::FParameters>();
		CSCityFacade_Common(Job, In, int32(Bank), Tries->Common);
		CSCityFacade_AttachTables(GraphBuilder, Attach, PiecesF, PiecesU, Tris, Regions, Tries->Tables);
		Tries->Lists = Lists;
		Tries->FacadeMass = GraphBuilder.CreateSRV(Mass);
		Tries->FacadeCounts = CountsUAV;
		Tries->AttachOffsetsRW = OffsetsUAV;
		Tries->FacadeIndirectArgs = Args;
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachCount bank %u", Bank), AttachCountShader, Tries, Args, ArgsOffset);
	}
	if (bAttach)
	{
		FCSCityFacadeAttachScanCS::FParameters* Runs = GraphBuilder.AllocParameters<FCSCityFacadeAttachScanCS::FParameters>();
		CSCityFacade_Common(Job, In, 0, Runs->Common);
		Runs->AttachOffsetsRW = OffsetsUAV;
		TShaderMapRef<FCSCityFacadeAttachScanCS> RunsShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachScan"), RunsShader, Runs, FIntVector(1, 1, 1));
		GraphBuilder.QueueBufferExtraction(Offsets, &Job.AttachOffsets, ERHIAccess::SRVMask);
	}

	// Back in one go: the counts, then the banks' stats.
	const uint32 StatWords = Banks * uint32(FacadeBankStatWords);
	FRDGBufferDesc ReadoutDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), CountWords + StatWords);
	ReadoutDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Readout = GraphBuilder.CreateBuffer(ReadoutDesc, TEXT("CSCityFacade.Readout"));
	AddCopyBufferPass(GraphBuilder, Readout, 0, Counts, 0, uint64(CountWords) * sizeof(uint32));
	AddCopyBufferPass(GraphBuilder, Readout, uint64(CountWords) * sizeof(uint32), Stats, 0, uint64(StatWords) * sizeof(uint32));
	Job.CountsReadback = new FRHIGPUBufferReadback(TEXT("CSCityFacade.CountsReadback"));
	AddEnqueueCopyPass(GraphBuilder, Job.CountsReadback, Readout, (CountWords + StatWords) * sizeof(uint32));
	if (Job.bReadMass)
	{
		Job.MassReadback = new FRHIGPUBufferReadback(TEXT("CSCityFacade.MassReadback"));
		AddEnqueueCopyPass(GraphBuilder, Job.MassReadback, Mass, sizeof(FUintVector4) * 4u * Buildings);
		if (Job.NumDrawn > 0u)
		{
			Job.MassCellsReadback = new FRHIGPUBufferReadback(TEXT("CSCityFacade.MassCellsReadback"));
			AddEnqueueCopyPass(GraphBuilder, Job.MassCellsReadback, MassCells, Job.NumDrawn * FacadeDrawnWords * sizeof(uint32));
		}
	}
	GraphBuilder.QueueBufferExtraction(BuildingsF, &Job.BuildingsFBuffer, ERHIAccess::SRVMask);
	GraphBuilder.QueueBufferExtraction(BuildingsU, &Job.BuildingsUBuffer, ERHIAccess::SRVMask);
	GraphBuilder.QueueBufferExtraction(Mass, &Job.MassBuffer, ERHIAccess::SRVMask);
	GraphBuilder.QueueBufferExtraction(MassCells, &Job.MassCellsBuffer, ERHIAccess::SRVMask);
	GraphBuilder.QueueBufferExtraction(List, &Job.BankList, ERHIAccess::SRVMask);
	GraphBuilder.QueueBufferExtraction(First, &Job.BankFirst, ERHIAccess::SRVMask);
	GraphBuilder.QueueBufferExtraction(Stats, &Job.BankStats, ERHIAccess::SRVMask);
	GraphBuilder.Execute();
}

// Render thread: the counts and stats, and the massing if asked for, read once they are back. False while they are not; State 2 when they
// could not be read.
bool CSCityFacade_ParseCounts(FFacadeJob& Job)
{
	if (!Job.CountsReadback || !Job.CountsReadback->IsReady() || (Job.MassReadback && !Job.MassReadback->IsReady())
		|| (Job.MassCellsReadback && !Job.MassCellsReadback->IsReady())) return false;
	const int32 Banks = Job.NumBanks();
	const uint32 CountWords = uint32(Banks) * uint32(FacadeAllSlots + 1);
	const uint32 Words = CountWords + uint32(Banks) * uint32(FacadeBankStatWords);
	const uint32* Back = static_cast<const uint32*>(Job.CountsReadback->Lock(Words * sizeof(uint32)));
	if (!Back)
	{
		Job.State.store(2, std::memory_order_release);
		return false;
	}
	Job.Results.SetNum(Banks);
	Job.AttachTotal = 0;
	for (int32 Bank = 0; Bank < Banks; Bank++)
	{
		FFacadeBankResult& Result = Job.Results[Bank];
		const uint32* Counts = Back + Bank * (FacadeAllSlots + 1);
		FMemory::Memcpy(Result.Counts, Counts, sizeof(Result.Counts));
		Result.Tries = Counts[FacadeAllSlots];
		const uint32* Stats = Back + CountWords + Bank * FacadeBankStatWords;
		Result.Buildings = int32(Stats[0]);
		Result.Threads = int32(Stats[1]);
		Result.LeftOut = int32(Stats[8]);
		if (Result.LeftOut > 0) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCityFacade: %d buildings left out of a write's bank %d: past the most bays a bank may run in one (%u)"), Result.LeftOut, Bank, Stats[1]);
		Result.Narrow = int32(Stats[9]);
		Result.Dropped = int32(Stats[10]);
		if (Result.Dropped > 0) UE_LOG(LogCSRoadNet, Verbose, TEXT("CSCityFacade: %d buildings of a write's bank %d dropped: their corners take a whole side of their box"), Result.Dropped, Bank);
		Result.Bounds = Result.Buildings > 0 ? FBox(FVector(CSCityFacade_Unordered(~Stats[2]), CSCityFacade_Unordered(~Stats[3]), CSCityFacade_Unordered(~Stats[4])),
			FVector(CSCityFacade_Unordered(Stats[5]), CSCityFacade_Unordered(Stats[6]), CSCityFacade_Unordered(Stats[7]))) : FBox(ForceInit);
		if (Job.HasAttach(Bank)) Job.AttachTotal += Result.Tries;
	}
	Job.CountsReadback->Unlock();
	if (Job.MassReadback)
	{
		const uint32 Bytes = sizeof(FUintVector4) * 4u * uint32(Job.NumBuildings());
		if (const void* MassBack = Job.MassReadback->Lock(Bytes))
		{
			Job.Mass.SetNumUninitialized(Job.NumBuildings() * 4);
			FMemory::Memcpy(Job.Mass.GetData(), MassBack, Bytes);
			Job.MassReadback->Unlock();
		}
	}
	if (Job.MassCellsReadback)
	{
		const uint32 Bytes = Job.NumDrawn * FacadeDrawnWords * sizeof(uint32);
		if (const void* CellsBack = Job.MassCellsReadback->Lock(Bytes))
		{
			Job.MassCells.SetNumUninitialized(int32(Job.NumDrawn * FacadeDrawnWords));
			FMemory::Memcpy(Job.MassCells.GetData(), CellsBack, Bytes);
			Job.MassCellsReadback->Unlock();
		}
	}
	return true;
}

// Lays out Key's run of a family for Rows rows (0: none) on the render thread (CityEditGpu C7), moving the other keys' runs as it must, all in
// Graph. Several keys: the runs back to back; when they outgrow the buffer a new one at the next capacity step, the runs before and after
// Key's copied over; else what comes after Key's run moved by a copy through a scratch buffer when its length changes; none left, the rows
// let go. One key: its run is the whole buffer at A10's capacity steps (the room past its count is what a write may append past it, as
// before C7), nothing copied. Returns the rows as Graph has them (null: none left), and the run's first row and its length.
FRDGBufferRef CSCityFacade_PlaceRun(FRDGBuilder& GraphBuilder, FFacadeFamilyGpu& Family, const FIntPoint& Key, uint32 Rows, bool bManyKeys, uint32& OutFirst, uint32& OutLength)
{
	constexpr uint64 RowBytes = CS_GPU_INSTANCED_ROW_FLOAT4S * sizeof(FVector4f);
	OutFirst = 0;
	OutLength = 0;
	// New rows come with a count of their own (past their capacity): until the write lands, the component draws the rows it has by their
	// own count (the old rows by the new count would draw rows past what they hold).
	auto Allocate = [&Family](uint32 Capacity)
	{
		Family.Rows = AllocateRows(Capacity);
		Family.Capacity = Capacity;
		Family.Serial++;
	};
	auto Release = [&Family]()
	{
		Family.Rows = nullptr;
		Family.Capacity = 0;
		Family.Runs.Reset();
		Family.Total = 0;
		Family.Serial++;
	};
	if (!bManyKeys)
	{
		const uint32 Capacity = CSCityFacade_Capacity(Family.Rows.IsValid() ? Family.Capacity : 0u, Rows);
		if (Capacity == 0)
		{
			Release();
			return nullptr;
		}
		if (!Family.Rows.IsValid() || Family.Capacity != Capacity) Allocate(Capacity);
		Family.Runs.Reset();
		Family.Runs.Emplace(Key, Rows);
		Family.Total = Rows;
		OutLength = Family.Capacity;
		return GraphBuilder.RegisterExternalBuffer(Family.Rows, TEXT("CSCityFacade.Rows"));
	}
	int32 Run = INDEX_NONE;
	uint32 First = 0;
	for (int32 Index = 0; Index < Family.Runs.Num() && Run == INDEX_NONE; Index++)
	{
		if (Family.Runs[Index].Key == Key) Run = Index;
		else First += Family.Runs[Index].Value;
	}
	const uint32 Old = Run != INDEX_NONE ? Family.Runs[Run].Value : 0u;
	// A key with no run starts after every other's: nothing comes after it.
	const uint32 Tail = Family.Total - First - Old;
	const uint32 Total = Family.Total - Old + Rows;
	if (Total == 0)
	{
		Release();
		return nullptr;
	}
	FRDGBufferRef Buffer = Family.Rows.IsValid() ? GraphBuilder.RegisterExternalBuffer(Family.Rows, TEXT("CSCityFacade.Rows")) : nullptr;
	if (!Buffer || Total > Family.Capacity)
	{
		const FRDGBufferRef Was = Buffer;
		Allocate(CSCityFacade_Capacity(0u, Total));
		Buffer = GraphBuilder.RegisterExternalBuffer(Family.Rows, TEXT("CSCityFacade.Rows"));
		if (Was && First > 0) AddCopyBufferPass(GraphBuilder, Buffer, 0, Was, 0, First * RowBytes);
		if (Was && Tail > 0) AddCopyBufferPass(GraphBuilder, Buffer, (First + Rows) * RowBytes, Was, (First + Old) * RowBytes, Tail * RowBytes);
	}
	else if (Rows != Old && Tail > 0)
	{
		FRDGBufferDesc MovedDesc = FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), Tail * CS_GPU_INSTANCED_ROW_FLOAT4S);
		MovedDesc.Usage |= EBufferUsageFlags::SourceCopy;
		const FRDGBufferRef Moved = GraphBuilder.CreateBuffer(MovedDesc, TEXT("CSCityFacade.RunsMoved"));
		AddCopyBufferPass(GraphBuilder, Moved, 0, Buffer, (First + Old) * RowBytes, Tail * RowBytes);
		AddCopyBufferPass(GraphBuilder, Buffer, (First + Rows) * RowBytes, Moved, 0, Tail * RowBytes);
	}
	if (Run != INDEX_NONE && Rows == 0) Family.Runs.RemoveAt(Run);
	else if (Run != INDEX_NONE) Family.Runs[Run].Value = Rows;
	else if (Rows > 0) Family.Runs.Emplace(Key, Rows);
	Family.Total = Total;
	OutFirst = First;
	OutLength = Rows;
	return Buffer;
}

// Whether a family's rows have a run of Key.
bool CSCityFacade_HoldsRun(const FFacadeFamilyGpu& Family, const FIntPoint& Key)
{
	return Family.Runs.ContainsByPredicate([&Key](const TPair<FIntPoint, uint32>& Run) { return Run.Key == Key; });
}

// The counts are back: each family the write touches has its run of the key laid out for its count (CityEditGpu C7: the families the key
// had runs in that this write no longer writes lose them), several keys' runs hidden first, and each bank's modules written into its runs
// from its own bays, with the massing, the buildings and the banks' lists the count graph left (nothing drawn or uploaded again). With
// attachments, then: each bank's tries fitted into candidates in their buildings' runs, every bank's candidates weighed against each other a
// round at a time, and each bank's kept ones written to its meshes' runs. Then each family's counter: several keys, all its runs; one key,
// what the write appended.
void CSCityFacade_RunModules(FRHICommandListImmediate& RHICmdList, FFacadeJob& Job)
{
	const int32 Banks = Job.NumBanks();
	const uint32 Buildings = uint32(Job.NumBuildings());
	FFacadePageGpu& Page = *Job.PageGpu;
	FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.Modules"));
	constexpr int32 PerPass = FCSCityFacadeModulesCS::SlotsPerPass;
	const bool bAttach = Job.AttachTotal > 0 && Job.AttachOffsets.IsValid();
	const bool bInputs = Job.MassBuffer.IsValid() && Job.MassCellsBuffer.IsValid() && Job.Results.Num() == Banks;
	// What each of a bank's slots gets: its count (an attachment mesh's only if its bank's attachments ran).
	TArray<bool> bBankAttach;
	bBankAttach.SetNumZeroed(Banks);
	Job.LandCounts.SetNumZeroed(Banks * FacadeAllSlots);
	for (int32 Bank = 0; Bank < Banks; Bank++)
	{
		bBankAttach[Bank] = bAttach && Job.HasAttach(Bank) && Job.AttachBuffers.IsValidIndex(Bank) && Job.AttachBuffers[Bank].PiecesF.IsValid();
		for (int32 Slot = 0; Slot < FacadeAllSlots; Slot++)
		{
			const int32 At = Bank * FacadeAllSlots + Slot;
			Job.LandCounts[At] = bInputs && Job.FamilyIds[At] != INDEX_NONE && (Slot < FacadeSlots || bBankAttach[Bank]) ? Job.Results[Bank].Counts[Slot] : 0u;
		}
	}
	// Each family the write touches, its run laid out: those of the write's slots (with anything, or with a run of the key to give up),
	// then those the key had runs in that the write no longer has.
	struct FUse
	{
		FRDGBufferRef Rows = nullptr;
		uint32 First = 0;
		uint32 Length = 0;
	};
	TArray<FUse> Uses;
	Uses.SetNum(Banks * FacadeAllSlots);
	TMap<int32, FRDGBufferRef> Touched;
	auto Place = [&](int32 Family, uint32 Count, FUse* Use)
	{
		FFacadeFamilyGpu& Rows = Page.Families.FindOrAdd(Family);
		uint32 First = 0;
		uint32 Length = 0;
		const FRDGBufferRef Buffer = CSCityFacade_PlaceRun(GraphBuilder, Rows, Job.Key, Count, Job.bManyKeys, First, Length);
		Touched.Add(Family, Buffer);
		if (Use && Buffer && Count > 0)
		{
			Use->Rows = Buffer;
			Use->First = First;
			Use->Length = Length;
		}
	};
	TSet<int32> Planned;
	for (int32 At = 0; At < Banks * FacadeAllSlots; At++)
	{
		const int32 Family = Job.FamilyIds[At];
		if (Family == INDEX_NONE) continue;
		Planned.Add(Family);
		const FFacadeFamilyGpu* Rows = Page.Families.Find(Family);
		if (Job.LandCounts[At] > 0 || (Rows && CSCityFacade_HoldsRun(*Rows, Job.Key))) Place(Family, Job.LandCounts[At], &Uses[At]);
	}
	TArray<int32> Gone;
	for (const TPair<int32, FFacadeFamilyGpu>& Pair : Page.Families) if (!Planned.Contains(Pair.Key) && CSCityFacade_HoldsRun(Pair.Value, Job.Key)) Gone.Add(Pair.Key);
	for (const int32 Family : Gone) Place(Family, 0u, nullptr);
	// The write's cursors, a uint a bank's slot.
	FRDGBufferDesc CursorDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(Banks * FacadeAllSlots));
	CursorDesc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Cursor = GraphBuilder.CreateBuffer(CursorDesc, TEXT("CSCityFacade.RunCursor"));
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Cursor), 0u);
	// A pass's locals short of runs write a scratch buffer: cleared, never written (nothing maps there).
	FRDGBufferRef SpareRows = nullptr;
	auto Spare = [&]()
	{
		if (!SpareRows)
		{
			SpareRows = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(FVector4f), CS_GPU_INSTANCED_ROW_FLOAT4S), TEXT("CSCityFacade.SpareRows"));
			AddClearUAVFloatPass(GraphBuilder, GraphBuilder.CreateUAV(FRDGBufferUAVDesc(SpareRows, PF_A32B32G32R32F)), 0.0f);
		}
		return SpareRows;
	};
	// Several keys: each run hidden before the write fills it, so that what it leaves of the run draws nothing.
	if (Job.bManyKeys)
	{
		TArray<int32> Runs;
		for (int32 At = 0; At < Uses.Num(); At++) if (Uses[At].Rows && Uses[At].Length > 0) Runs.Add(At);
		TShaderMapRef<FCSCityFacadeHideCS> HideShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		for (int32 First = 0; First < Runs.Num(); First += PerPass)
		{
			FCSCityFacadeHideCS::FParameters* Hide = GraphBuilder.AllocParameters<FCSCityFacadeHideCS::FParameters>();
			FRDGBufferUAVRef* RowUAVs[PerPass] = { &Hide->FacadeRows0, &Hide->FacadeRows1, &Hide->FacadeRows2, &Hide->FacadeRows3, &Hide->FacadeRows4 };
			uint32 Firsts[PerPass] = {};
			uint32 Lengths[PerPass] = {};
			uint32 Most = 0;
			for (int32 Local = 0; Local < PerPass; Local++)
			{
				FRDGBufferRef Buffer;
				if (First + Local < Runs.Num())
				{
					const FUse& Use = Uses[Runs[First + Local]];
					Buffer = Use.Rows;
					Firsts[Local] = Use.First;
					Lengths[Local] = Use.Length;
					Most = FMath::Max(Most, Use.Length);
				}
				else Buffer = Spare();
				*RowUAVs[Local] = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Buffer, PF_A32B32G32R32F));
			}
			Hide->FacadeHideFirstLo = FUintVector4(Firsts[0], Firsts[1], Firsts[2], Firsts[3]);
			Hide->FacadeHideFirstHi = Firsts[4];
			Hide->FacadeHideCountLo = FUintVector4(Lengths[0], Lengths[1], Lengths[2], Lengths[3]);
			Hide->FacadeHideCountHi = Lengths[4];
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.Hide %d runs", FMath::Min(PerPass, Runs.Num() - First)), HideShader, Hide, CSCityFacade_Groups(Most));
		}
	}
	// Up to 5 of a bank's slots' runs to a pass (their ids less Base), each through its cursor.
	auto BindRuns = [&](int32 Bank, TConstArrayView<int32> Slots, uint32 Base, FRDGBufferUAVRef* const* RowUAVs, FUintVector4& IdsLo, uint32& IdsHi, FUintVector4& LengthLo, uint32& LengthHi, FUintVector4& FirstLo, uint32& FirstHi)
	{
		uint32 Ids[PerPass] = { MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32, MAX_uint32 };
		uint32 Lengths[PerPass] = {};
		uint32 Firsts[PerPass] = {};
		for (int32 Local = 0; Local < PerPass; Local++)
		{
			FRDGBufferRef Buffer;
			if (Local < Slots.Num())
			{
				const FUse& Use = Uses[Bank * FacadeAllSlots + Slots[Local]];
				Buffer = Use.Rows;
				Ids[Local] = uint32(Slots[Local]) - Base;
				Lengths[Local] = Use.Length;
				Firsts[Local] = Use.First;
			}
			else Buffer = Spare();
			*RowUAVs[Local] = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Buffer, PF_A32B32G32R32F));
		}
		IdsLo = FUintVector4(Ids[0], Ids[1], Ids[2], Ids[3]);
		IdsHi = Ids[4];
		LengthLo = FUintVector4(Lengths[0], Lengths[1], Lengths[2], Lengths[3]);
		LengthHi = Lengths[4];
		FirstLo = FUintVector4(Firsts[0], Firsts[1], Firsts[2], Firsts[3]);
		FirstHi = Firsts[4];
	};
	TArray<TArray<int32>> Used;
	TArray<TArray<int32>> AttachUsed;
	Used.SetNum(Banks);
	AttachUsed.SetNum(Banks);
	bool bAny = bAttach;
	for (int32 Bank = 0; Bank < Banks; Bank++)
	{
		for (int32 Slot = 0; Slot < FacadeAllSlots; Slot++)
		{
			if (!Uses[Bank * FacadeAllSlots + Slot].Rows) continue;
			(Slot < FacadeSlots ? Used[Bank] : AttachUsed[Bank]).Add(Slot);
			bAny = true;
		}
	}
	FCSCityFacadeInputs In;
	FCSCityFacadeBankLists Lists;
	FRDGBufferSRVRef MassSRV = nullptr;
	if (bAny && bInputs)
	{
		In.BuildingsF = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Job.BuildingsFBuffer, TEXT("CSCityFacade.BuildingsF")));
		In.BuildingsU = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Job.BuildingsUBuffer, TEXT("CSCityFacade.BuildingsU")));
		In.Field = BindField(GraphBuilder, Job.Field.Get());
		MassSRV = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Job.MassBuffer, TEXT("CSCityFacade.Mass")));
		In.MassCells = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Job.MassCellsBuffer, TEXT("CSCityFacade.MassCells")));
		Lists.FacadeBankList = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Job.BankList, TEXT("CSCityFacade.BankList")));
		Lists.FacadeBankFirst = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Job.BankFirst, TEXT("CSCityFacade.BankFirst")));
		Lists.FacadeBankStats = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Job.BankStats, TEXT("CSCityFacade.BankStats")));
	}
	TShaderMapRef<FCSCityFacadeModulesCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	for (int32 Bank = 0; Bank < Banks && MassSRV; Bank++)
	{
		const int32 Threads = Job.Results[Bank].Threads;
		if (Threads <= 0) continue;
		for (int32 First = 0; First < Used[Bank].Num(); First += PerPass)
		{
			const int32 Count = FMath::Min(PerPass, Used[Bank].Num() - First);
			FCSCityFacadeModulesCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityFacadeModulesCS::FParameters>();
			CSCityFacade_Common(Job, In, Bank, Params->Common);
			Params->Lists = Lists;
			Params->FacadeMass = MassSRV;
			Params->FacadeRunCursor = GraphBuilder.CreateUAV(Cursor);
			Params->FacadeCursorBase = uint32(Bank * FacadeAllSlots);
			FRDGBufferUAVRef* RowUAVs[PerPass] = { &Params->FacadeRows0, &Params->FacadeRows1, &Params->FacadeRows2, &Params->FacadeRows3, &Params->FacadeRows4 };
			BindRuns(Bank, MakeArrayView(Used[Bank]).Slice(First, Count), 0u, RowUAVs, Params->FacadeSlotIdsLo, Params->FacadeSlotIdsHi, Params->FacadeCapacityLo, Params->FacadeCapacityHi, Params->FacadeRunFirstLo, Params->FacadeRunFirstHi);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.Modules bank %d, %d of %d slots", Bank, Count, Used[Bank].Num()), Shader, Params, CSCityFacade_Groups(uint32(Threads)));
		}
	}
	if (bAttach && MassSRV)
	{
		const uint32 Total = Job.AttachTotal;
		FRDGBufferRef Offsets = GraphBuilder.RegisterExternalBuffer(Job.AttachOffsets, TEXT("CSCityFacade.AttachOffsets"));
		FRDGBufferRef AttachCursor = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Buildings), TEXT("CSCityFacade.AttachCursor"));
		FRDGBufferDesc CandFDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Total * 3u);
		FRDGBufferDesc CandUDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Total);
		FRDGBufferDesc StateDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), Total);
		for (FRDGBufferDesc* Desc : { &CandFDesc, &CandUDesc, &StateDesc }) Desc->Usage |= EBufferUsageFlags::SourceCopy;
		FRDGBufferRef CandF = GraphBuilder.CreateBuffer(CandFDesc, TEXT("CSCityFacade.AttachCandF"));
		FRDGBufferRef CandU = GraphBuilder.CreateBuffer(CandUDesc, TEXT("CSCityFacade.AttachCandU"));
		const FRDGBufferRef States[2] = { GraphBuilder.CreateBuffer(StateDesc, TEXT("CSCityFacade.AttachStateA")), GraphBuilder.CreateBuffer(StateDesc, TEXT("CSCityFacade.AttachStateB")) };
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(AttachCursor), 0u);
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(States[0]), 0u);
		// Each bank's tables, as the count graph uploaded them.
		TArray<FCSCityFacadeAttachTables> Tables;
		Tables.SetNum(Banks);
		float Reach = 0.0f;
		for (int32 Bank = 0; Bank < Banks; Bank++)
		{
			if (!bBankAttach[Bank]) continue;
			const FCSCityFacadeAttachBuffers& Kept = Job.AttachBuffers[Bank];
			CSCityFacade_AttachTables(GraphBuilder, Job.Attach(Bank), GraphBuilder.RegisterExternalBuffer(Kept.PiecesF), GraphBuilder.RegisterExternalBuffer(Kept.PiecesU),
				GraphBuilder.RegisterExternalBuffer(Kept.Tris), GraphBuilder.RegisterExternalBuffer(Kept.Regions), Tables[Bank]);
			Reach = FMath::Max(Reach, Job.Attach(Bank).Reach);
		}
		// Each bank's tries fitted to its walls: each that fits a candidate, in its building's run.
		TShaderMapRef<FCSCityFacadeAttachCS> FitShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		for (int32 Bank = 0; Bank < Banks; Bank++)
		{
			if (!bBankAttach[Bank] || Job.Results[Bank].Threads <= 0) continue;
			FCSCityFacadeAttachCS::FParameters* Fit = GraphBuilder.AllocParameters<FCSCityFacadeAttachCS::FParameters>();
			CSCityFacade_Common(Job, In, Bank, Fit->Common);
			Fit->Tables = Tables[Bank];
			Fit->Lists = Lists;
			Fit->FacadeMass = MassSRV;
			Fit->AttachOffsets = GraphBuilder.CreateSRV(Offsets);
			Fit->AttachCursor = GraphBuilder.CreateUAV(AttachCursor);
			Fit->AttachCandF = GraphBuilder.CreateUAV(CandF);
			Fit->AttachCandU = GraphBuilder.CreateUAV(CandU);
			Fit->AttachState = GraphBuilder.CreateUAV(States[0]);
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachFit bank %d", Bank), FitShader, Fit, CSCityFacade_Groups(uint32(Job.Results[Bank].Threads)));
		}
		// The rounds, every bank's candidates at once, each round reading one state buffer and writing the other; the last leaves them
		// in the first.
		TShaderMapRef<FCSCityFacadeAttachResolveCS> ResolveShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		for (int32 Round = 0; Round < FCSCityFacadeAttachResolveCS::Rounds; Round++)
		{
			FCSCityFacadeAttachResolveCS::FParameters* Resolve = GraphBuilder.AllocParameters<FCSCityFacadeAttachResolveCS::FParameters>();
			CSCityFacade_Common(Job, In, 0, Resolve->Common);
			Resolve->FacadeMass = MassSRV;
			Resolve->AttachOffsets = GraphBuilder.CreateSRV(Offsets);
			Resolve->AttachCursor = GraphBuilder.CreateSRV(AttachCursor);
			Resolve->AttachCandF = GraphBuilder.CreateSRV(CandF);
			Resolve->AttachCandU = GraphBuilder.CreateSRV(CandU);
			Resolve->AttachStateIn = GraphBuilder.CreateSRV(States[Round & 1]);
			Resolve->AttachStateOut = GraphBuilder.CreateUAV(States[(Round + 1) & 1]);
			Resolve->AttachTotal = Total;
			Resolve->AttachFinal = Round + 1 == FCSCityFacadeAttachResolveCS::Rounds ? 1u : 0u;
			Resolve->AttachReach = Reach;
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachResolve %d", Round), ResolveShader, Resolve, CSCityFacade_Groups(Total));
		}
		static_assert((FCSCityFacadeAttachResolveCS::Rounds & 1) == 0, "the rounds leave the states in the first buffer");
		const FRDGBufferRef Final = States[0];
		// Each bank's kept ones written into its meshes' runs, 5 meshes a pass, from the pieces its tables have.
		TShaderMapRef<FCSCityFacadeAttachWriteCS> WriteShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		for (int32 Bank = 0; Bank < Banks; Bank++)
		{
			if (!bBankAttach[Bank]) continue;
			for (int32 First = 0; First < AttachUsed[Bank].Num(); First += PerPass)
			{
				const int32 Count = FMath::Min(PerPass, AttachUsed[Bank].Num() - First);
				FCSCityFacadeAttachWriteCS::FParameters* Write = GraphBuilder.AllocParameters<FCSCityFacadeAttachWriteCS::FParameters>();
				CSCityFacade_Common(Job, In, Bank, Write->Common);
				Write->FacadeMass = MassSRV;
				Write->AttachPiecesF = Tables[Bank].AttachPiecesF;
				Write->AttachPiecesU = Tables[Bank].AttachPiecesU;
				Write->AttachCandF = GraphBuilder.CreateSRV(CandF);
				Write->AttachCandU = GraphBuilder.CreateSRV(CandU);
				Write->AttachState = GraphBuilder.CreateSRV(Final);
				Write->AttachTotal = Total;
				Write->FacadeRunCursor = GraphBuilder.CreateUAV(Cursor);
				Write->FacadeCursorBase = uint32(Bank * FacadeAllSlots + FacadeSlots);
				FRDGBufferUAVRef* RowUAVs[PerPass] = { &Write->FacadeRows0, &Write->FacadeRows1, &Write->FacadeRows2, &Write->FacadeRows3, &Write->FacadeRows4 };
				BindRuns(Bank, MakeArrayView(AttachUsed[Bank]).Slice(First, Count), uint32(FacadeSlots), RowUAVs, Write->FacadeSlotIdsLo, Write->FacadeSlotIdsHi, Write->FacadeCapacityLo, Write->FacadeCapacityHi,
					Write->FacadeRunFirstLo, Write->FacadeRunFirstHi);
				FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityFacade.AttachWrite bank %d, %d of %d meshes", Bank, Count, AttachUsed[Bank].Num()), WriteShader, Write, CSCityFacade_Groups(Total));
			}
		}
		if (Job.ReadBank != INDEX_NONE)
		{
			const FRDGBufferRef Read[3] = { CandF, CandU, Final };
			const uint32 Bytes[3] = { Total * 3u * uint32(sizeof(FVector4f)), Total * uint32(sizeof(FUintVector4)), Total * uint32(sizeof(uint32)) };
			for (int32 K = 0; K < 3; K++)
			{
				Job.AttachReadback[K] = new FRHIGPUBufferReadback(TEXT("CSCityFacade.AttachReadback"));
				AddEnqueueCopyPass(GraphBuilder, Job.AttachReadback[K], Read[K], Bytes[K]);
			}
		}
	}
	// Each family's count (in its rows, past the capacity): several keys, every run it holds; one key, what the write appended (as before
	// C7, past its count if the write found more than it counted, within the capacity's room).
	for (const TPair<int32, FRDGBufferRef>& Pair : Touched)
	{
		const FFacadeFamilyGpu& Rows = Page.Families.FindChecked(Pair.Key);
		if (!Pair.Value) continue;
		if (Job.bManyKeys) SetCount(GraphBuilder, Pair.Value, Rows.Capacity, Rows.Total);
		else CopyCount(GraphBuilder, Pair.Value, Rows.Capacity, Cursor, uint32(Pair.Key));
		// The instanced components' passes only read them, and leave their state to whoever wrote them.
		GraphBuilder.SetBufferAccessFinal(Pair.Value, ERHIAccess::SRVMask);
	}
	if (Job.ReadBank >= 0 && Job.ReadBank < Banks)
	{
		for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
		{
			const FUse& Use = Uses[Job.ReadBank * FacadeAllSlots + Slot];
			if (!Use.Rows) continue;
			Job.RowsReadback[Slot] = new FRHIGPUBufferReadback(TEXT("CSCityFacade.RowsReadback"));
			AddEnqueueCopyPass(GraphBuilder, Job.RowsReadback[Slot], Use.Rows, Job.LandCounts[Job.ReadBank * FacadeAllSlots + Slot] * CS_GPU_INSTANCED_ROW_FLOAT4S * sizeof(FVector4f));
		}
		Job.CursorReadback = new FRHIGPUBufferReadback(TEXT("CSCityFacade.CursorReadback"));
		AddEnqueueCopyPass(GraphBuilder, Job.CursorReadback, Cursor, uint32(Banks * FacadeAllSlots) * sizeof(uint32));
	}
	GraphBuilder.Execute();
	// What each family it touched came to, for the components when it lands.
	Job.FamiliesLanded.Reset();
	for (const TPair<int32, FRDGBufferRef>& Pair : Touched)
	{
		const FFacadeFamilyGpu& Rows = Page.Families.FindChecked(Pair.Key);
		FFacadeFamilyLanded& Landed = Job.FamiliesLanded.AddDefaulted_GetRef();
		Landed.Family = Pair.Key;
		Landed.Rows.Rows = Rows.Rows;
		Landed.Rows.Capacity = Rows.Capacity;
		Landed.Serial = Rows.Serial;
		if (Job.bManyKeys) Landed.Count = Rows.Total;
		else if (Job.LandCounts.IsValidIndex(Pair.Key)) Landed.Count = Job.LandCounts[Pair.Key];
		if (!Job.bManyKeys && Job.Meshes.IsValidIndex(Pair.Key)) Landed.Mesh = Job.Meshes[Pair.Key];
	}
	Job.bModulesRan = true;
}

// On the render thread: the counts, if they are back, and on with the write.
void FFacadeJob::Look(FRHICommandListImmediate& RHICmdList)
{
	FFacadeJob& Job = *this;
	if (Job.State.load(std::memory_order_relaxed) != 0) return;
	if (Job.NumBuildings() > 0 && !CSCityFacade_ParseCounts(Job)) return;
	if (Job.Serial != Job.Gpu->Latest.load(std::memory_order_acquire))
	{
		Job.State.store(2, std::memory_order_release);
		return;
	}
	CSCityFacade_RunModules(RHICmdList, Job);
	Job.State.store(1, std::memory_order_release);
}

// A building's massing from its 4 rows (row 0 as CSCityFacadeShared.ush lays it out); a drawn one's bays from MassCells (the write's, read
// back; none: its tiers stand on no bay).
FFacadeMassing CSCityFacade_Massing(const FUintVector4* Rows, TConstArrayView<uint32> MassCells)
{
	FFacadeMassing Out;
	Out.GridX = int32(Rows[0].X & MASS_BAYS_MASK);
	Out.GridY = int32((Rows[0].X >> MASS_GRID_Y_SHIFT) & MASS_BAYS_MASK);
	Out.Shape = ECSCityMassShape((Rows[0].X >> MASS_SHAPE_SHIFT) & MASS_KIND_MASK);
	Out.Stack = ECSCityMassStack((Rows[0].X >> MASS_STACK_SHIFT) & MASS_KIND_MASK);
	// The style its corners were made to take, + 1 (CityEditGpu wave 12 W2: 0 none), or FacadeMassDropped: no tiers then.
	const uint32 Corners = Rows[0].X >> MASS_CORNERS_SHIFT;
	Out.bDropped = Corners == FacadeMassDropped;
	Out.CornerFallback = Out.bDropped ? INDEX_NONE : int32(Corners) - 1;
	const int32 Tiers = Out.bDropped ? 0 : int32((Rows[0].X >> MASS_TIERS_SHIFT) & MASS_TIERS_MASK);
	Out.Storeys = int32(Rows[0].Y);
	Out.OverhangFaces = Rows[0].Z & MASS_FACES_MASK;
	Out.OverhangDepth = int32(Rows[0].Z >> MASS_DEPTH_SHIFT);
	Out.Style = int32(Rows[1].Z);
	if (Out.Shape == ECSCityMassShape::Drawn)
	{
		// CityBitmapLayout_Plan.md step 2: its tiers' tops a byte each in row 2's x and y (the lowest first; a tier runs from the top of the one
		// below to its own), how many in its z; its bays a byte each in its region of the mass cells (row 1's x), a bit a tier standing on it.
		const int32 Drawn = Out.bDropped ? 0 : FMath::Min(int32(Rows[2].Z), int32(FACADE_MAX_TIERS));
		const uint64 Tops = uint64(Rows[2].X) | (uint64(Rows[2].Y) << 32);
		const uint64 Region = uint64(Rows[1].X) * FacadeDrawnWords;
		const bool bBays = Region + FacadeDrawnWords <= uint64(MassCells.Num());
		for (int32 T = 0; T < Drawn; T++)
		{
			FFacadeTier& Tier = Out.Tiers.AddDefaulted_GetRef();
			Tier.First = T > 0 ? int32((Tops >> ((T - 1) * 8)) & 255u) : 0;
			Tier.End = int32((Tops >> (T * 8)) & 255u);
			Tier.Cells.SetNumZeroed(Out.GridX * Out.GridY);
			if (!bBays) continue;
			for (int32 J = 0; J < Out.GridY; J++) for (int32 I = 0; I < Out.GridX; I++) Tier.Cells[J * Out.GridX + I] = uint8((MassCells[int32(Region) + J * (FacadeMaxBays / 4) + I / 4] >> ((I & 3) * 8 + T)) & 1u);
		}
		return Out;
	}
	auto In = [](uint32 Rect, int32 I, int32 J) { return I >= int32(Rect & 255u) && I < int32((Rect >> 8) & 255u) && J >= int32((Rect >> 16) & 255u) && J < int32(Rect >> 24); };
	const uint32 Clips[3] = { Rows[2].X, Rows[2].Z, Rows[3].X };
	const uint32 Ranges[3] = { Rows[2].Y, Rows[2].W, Rows[3].Y };
	for (int32 T = 0; T < Tiers; T++)
	{
		FFacadeTier& Tier = Out.Tiers.AddDefaulted_GetRef();
		Tier.First = int32(Ranges[T] & 0xFFFFu);
		Tier.End = int32(Ranges[T] >> 16);
		Tier.Cells.SetNumZeroed(Out.GridX * Out.GridY);
		for (int32 J = 0; J < Out.GridY; J++) for (int32 I = 0; I < Out.GridX; I++) Tier.Cells[J * Out.GridX + I] = In(Clips[T], I, J) && !In(Rows[1].X, I, J) && !In(Rows[1].Y, I, J) ? 1 : 0;
	}
	return Out;
}

// A write's buildings as the passes take them: each with a box, relative to Origin. Its grid and storeys are the GPU's to round (with the
// kit of the bank its walls vote for), and its threads the bank scan's to count. CityBitmapLayout_Plan.md step 2: with Cells (where the
// shapes are), a building with a shape (not an air block) is drawn, the drawn ones numbered in the write's order (FacadeMaxDrawn at most:
// those past them put together as ever).
void CSCityFacade_Inputs(TConstArrayView<FFacadeBuilding> Buildings, const FVector& Origin, const FFacadeCellsIn& Cells, FFacadeJob& Job)
{
	Job.Origin = Origin;
	Job.CellsIn = Cells;
	Job.NumDrawn = 0u;
	Job.BuildingsF.Reserve(Buildings.Num() * 3);
	Job.BuildingsU.Reserve(Buildings.Num());
	for (const FFacadeBuilding& Building : Buildings)
	{
		const FBlock& Block = Building.Block;
		if (!FacadeTakes(Block)) continue;
		const FVector Base = Block.Base - Origin;
		const FVector2D Front = Block.Front.GetSafeNormal();
		Job.BuildingsF.Add(FVector4f(float(Base.X), float(Base.Y), float(Base.Z), float(Building.Drop)));
		Job.BuildingsF.Add(FVector4f(float(Front.X), float(Front.Y), float(Building.DropX), float(Building.DropY)));
		Job.BuildingsF.Add(FVector4f(float(Block.Width), float(Block.Depth), float(Building.FrontRoom), float(Building.DoorAt)));
		// What it asks for, as CSCityFacadeShared.ush lays the word out (ASKED_*); an air block with the storey it starts at.
		const uint32 Airborne = Building.bAirborne ? (1u << ASKED_AIR_SHIFT) | (uint32(FMath::Clamp(Building.AirStorey, 0, int32(ASKED_STOREY_MASK))) << ASKED_STOREY_SHIFT) : 0u;
		// A shape asked for as drawn is Auto (only a massing read back is drawn); a drawn building's index among them + 1, its shape in w.
		const ECSCityMassShape Shape = Building.Shape == ECSCityMassShape::Drawn ? ECSCityMassShape::Auto : Building.Shape;
		const bool bDrawn = Cells.IsOn() && Building.Cells != 0u && !Building.bAirborne && Job.NumDrawn < FacadeMaxDrawn;
		if (bDrawn) Job.NumDrawn++;
		const uint32 Asked = (uint32(Shape) << ASKED_SHAPE_SHIFT) | (uint32(Building.Stack) << ASKED_STACK_SHIFT) | (uint32(Building.Overhang) << ASKED_OVERHANG_SHIFT)
			| (Building.bLockMassing ? 1u << ASKED_LOCKED_SHIFT : 0u) | (uint32(Building.CornerStyle) << ASKED_STYLE_SHIFT) | Airborne | (bDrawn ? Job.NumDrawn << ASKED_DRAWN_SHIFT : 0u);
		Job.BuildingsU.Add(FUintVector4(Building.Seed, FMath::AsUInt(float(Block.Height)), Asked, bDrawn ? Building.Cells : 0u));
	}
}

// Writes on their way, and whether the ticker is looking at them.
TArray<TSharedRef<FGpuWrite>> GGpuWrites;
bool GGpuWritesTicking = false;
std::atomic<bool> GGpuWritesLooking { false };

// Game thread: a page's families take what a write or a removal left them (CityEditGpu C7). Each one's component is made the first time it
// has rows (LandSlot), given new rows when they are another buffer, else told they changed; one whose rows are older than its component's
// (a later write landed first) is only told. Its box: several keys, every key's box of its bank; one key, the write's (Results). Several
// keys' components are named after the family's bank and slot.
void CSCityFacade_LandFamilies(FFacadePage& Page, AActor& Target, TConstArrayView<FFacadeFamilyLanded> Entries, const FVector& Origin, TConstArrayView<FFacadeBankResult> Results,
	const FTransform* ParentAtWrite = nullptr)
{
	for (const FFacadeFamilyLanded& Entry : Entries)
	{
		FFacadePage::FFamily* Family = Page.Families.Find(Entry.Family);
		if (!Family) continue;
		TObjectPtr<UCSGpuInstancedMeshComponent> Component = Family->Component.Get();
		if (Entry.Serial < Family->Serial)
		{
			if (Component) Component->NotifyInstanceSourceChanged();
			continue;
		}
		FBox Needed = !Page.Setup.bManyKeys && Results.IsValidIndex(Family->Bank) ? Results[Family->Bank].Bounds : FBox(ForceInit);
		if (Page.Setup.bManyKeys) for (const TPair<FIntPoint, FFacadePage::FKey>& Key : Page.Keys) if (Key.Value.Bounds.IsValidIndex(Family->Bank)) Needed += Key.Value.Bounds[Family->Bank];
		// The box it holds, kept while it holds this write (CSCityFacade_StableBounds): with the same buffers, the write lands as a notice.
		const FBox Kept = IsValid(Component) ? Component->GetInstanceSourceGPU().LocalBounds : FBox(ForceInit);
		if (!Page.Setup.bManyKeys) Family->Mesh = Entry.Mesh;
		const FString Name = Page.Setup.bManyKeys ? FString::Printf(TEXT("%s_%d_%d"), *Page.Setup.Name, Family->Bank, Family->Slot) : Page.Setup.Name;
		// CityEditGpu wave 12 N4: a hidden page's component made here as LandSlot makes one, hidden before it registers (no scene proxy, its
		// Nanite stand-in hidden alike: CSGpuInstancedMeshComponent.h); LandSlot then gives it its rows.
		if (Page.bHidden && Entry.Count > 0 && Family->Mesh.Get() && !IsValid(Component))
		{
			const FName Unique = MakeUniqueObjectName(&Target, UCSGpuInstancedMeshComponent::StaticClass(), FName(*Name));
			Component = NewObject<UCSGpuInstancedMeshComponent>(&Target, Unique, RF_Transient | RF_DuplicateTransient | RF_TextExportTransient);
			if (USceneComponent* Parent = Page.Setup.Parent.Get()) Component->SetupAttachment(Parent);
			Component->SetUsingAbsoluteLocation(!Page.Setup.bFollowParent);
			Component->SetUsingAbsoluteRotation(!Page.Setup.bFollowParent);
			Component->SetUsingAbsoluteScale(true);
			Component->SetVisibility(false);
			Component->RegisterComponent();
		}
		LandSlot(Target, Page.Setup.Parent.Get(), Name, Page.Setup.bFollowParent, Page.Setup.bManyKeys ? Page.Setup.Origin : Origin, CSCityFacade_StableBounds(Needed, Kept), Family->Mesh.Get(),
			Entry.Count, Entry.Rows, Component, ParentAtWrite);
		Family->Component = Component;
		Family->Serial = Entry.Serial;
	}
}

// A key's runs taken out of a page of several keys (CityEditGpu C7, RemoveFacadeKey): the runs after them moved up and each family's counter
// set in a graph of its own, run the next time the city's writes are looked at (no readback), then its families landed as a write's are.
struct FFacadeRemoval : public FGpuWrite
{
	TWeakPtr<FFacadePage> Page;
	TSharedPtr<FFacadePageGpu> PageGpu;
	FIntPoint Key = FIntPoint::ZeroValue;
	TArray<FFacadeFamilyLanded> FamiliesLanded;

	virtual void Look(FRHICommandListImmediate& RHICmdList) override
	{
		if (State.load(std::memory_order_relaxed) != 0) return;
		TArray<int32> Held;
		for (const TPair<int32, FFacadeFamilyGpu>& Pair : PageGpu->Families) if (CSCityFacade_HoldsRun(Pair.Value, Key)) Held.Add(Pair.Key);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.Removal"));
		for (const int32 Family : Held)
		{
			FFacadeFamilyGpu& Rows = PageGpu->Families.FindChecked(Family);
			uint32 First = 0;
			uint32 Length = 0;
			const FRDGBufferRef Buffer = CSCityFacade_PlaceRun(GraphBuilder, Rows, Key, 0u, /*bManyKeys*/ true, First, Length);
			if (Buffer)
			{
				SetCount(GraphBuilder, Buffer, Rows.Capacity, Rows.Total);
				GraphBuilder.SetBufferAccessFinal(Buffer, ERHIAccess::SRVMask);
			}
			FFacadeFamilyLanded& Landed = FamiliesLanded.AddDefaulted_GetRef();
			Landed.Family = Family;
			Landed.Rows.Rows = Rows.Rows;
			Landed.Rows.Capacity = Rows.Capacity;
			Landed.Serial = Rows.Serial;
			Landed.Count = Rows.Total;
		}
		GraphBuilder.Execute();
		State.store(1, std::memory_order_release);
	}

	virtual void Land() override
	{
		const TSharedPtr<FFacadePage> Pinned = Page.Pin();
		if (!Pinned.IsValid() || Pinned->bReleased || Pinned->bRetired) return;
		AActor* Target = Pinned->Setup.Owner.Get();
		if (!IsValid(Target)) return;
		CSCityFacade_LandFamilies(*Pinned, *Target, FamiliesLanded, Pinned->Setup.Origin, {});
		Pinned->Publish();
	}
};

// Game thread: the page's families take what the write left them, and the key counts as written once its latest write is in.
void FFacadeJob::Land()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CSCity_FacadeLand);
	FFacadeJob& Job = *this;
	const TSharedPtr<FFacadePage> Pinned = Job.Page.Pin();
	if (!Pinned.IsValid() || Pinned->bReleased || Pinned->bRetired || !Job.bModulesRan) return;
	FFacadePage& Into = *Pinned;
	AActor* Target = Into.Setup.Owner.Get();
	if (!IsValid(Target)) return;
	FFacadePage::FKey* Held = Into.Keys.Find(Job.Key);
	// Its boxes: its rows are in, whether or not a later write of it is on its way.
	if (Held && Job.Results.Num() == Job.NumBanks())
	{
		Held->Bounds.SetNum(Job.NumBanks());
		for (int32 Bank = 0; Bank < Job.NumBanks(); Bank++) Held->Bounds[Bank] = Job.Results[Bank].Bounds;
	}
	const bool bLatest = Job.Serial == Job.Gpu->Latest.load(std::memory_order_acquire);
	if (bLatest && !Into.Setup.bManyKeys) Into.Banks = Job.NumBanks();
	CSCityFacade_LandFamilies(Into, *Target, Job.FamiliesLanded, Job.Origin, Job.Results, Job.ParentAtWrite.GetPtrOrNull());
	if (Held && bLatest)
	{
		Held->bWritten = true;
		Held->Landings++;
	}
	Into.Publish();
	if (bLatest && Job.OnMassing && Job.Mass.Num() > 0)
	{
		TArray<FFacadeMassing> Massing;
		for (int32 Row = 0; Row + 4 <= Job.Mass.Num(); Row += 4) Massing.Add(CSCityFacade_Massing(&Job.Mass[Row], Job.MassCells));
		Job.OnMassing(Massing);
	}
}

// Game thread: those that have landed or come to nothing, off the list.
void CSCityGpuWrites_Finish()
{
	for (int32 I = 0; I < GGpuWrites.Num();)
	{
		const TSharedRef<FGpuWrite> Write = GGpuWrites[I];
		const int32 State = Write->State.load(std::memory_order_acquire);
		if (State == 0)
		{
			I++;
			continue;
		}
		GGpuWrites.RemoveAt(I);
		Write->Gpu->InFlight--;
		CSMeshWrite::AddWriteInFlight(-1);
		if (State == 1) Write->Land();
	}
}

void CSCityGpuWrites_Look()
{
	if (GGpuWrites.Num() == 0 || GGpuWritesLooking.exchange(true)) return;
	ENQUEUE_RENDER_COMMAND(CSCityGpuWritesLook)([Writes = GGpuWrites](FRHICommandListImmediate& RHICmdList)
	{
		GGpuWritesLooking.store(false);
		for (const TSharedRef<FGpuWrite>& Write : Writes) Write->Look(RHICmdList);
	});
}

// While LandMeshWrites waits: the GPU done with everything queued, a look at the counts, then what landed.
void CSCityGpuWrites_Pump()
{
	if (GGpuWrites.Num() == 0) return;
	ENQUEUE_RENDER_COMMAND(CSCityGpuWritesWait)([](FRHICommandListImmediate& RHICmdList) { RHICmdList.SubmitAndBlockUntilGPUIdle(); });
	CSCityGpuWrites_Look();
	FlushRenderingCommands();
	CSCityGpuWrites_Finish();
}
}

void AddGpuWrite(const TSharedRef<FGpuWrite>& Write)
{
	GGpuWrites.Add(Write);
	Write->Gpu->InFlight++;
	CSMeshWrite::AddWriteInFlight(1);
	CSMeshWrite::AddLandPump(&CSCityGpuWrites_Pump);
	if (GGpuWritesTicking) return;
	GGpuWritesTicking = true;
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
	{
		CSCityGpuWrites_Finish();
		CSCityGpuWrites_Look();
		GGpuWritesTicking = GGpuWrites.Num() > 0;
		return GGpuWritesTicking;
	}));
}

void WaitUntilLanded(FRHICommandListImmediate& RHICmdList, FGpuWrite& Write)
{
	RHICmdList.SubmitAndBlockUntilGPUIdle();
	// Not done yet: the counts not back, or counted again for want of room (CityEditGpu C3): the GPU given what Look added and waited for.
	for (int32 Round = 0; Round < 1000 && Write.State.load() == 0; Round++)
	{
		Write.Look(RHICmdList);
		if (Write.State.load() == 0) RHICmdList.SubmitAndBlockUntilGPUIdle();
	}
	RHICmdList.SubmitAndBlockUntilGPUIdle();
}

void WaitForReadback(FRHIGPUBufferReadback& Readback)
{
	for (int32 Round = 0; Round < 1000 && !Readback.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
}

bool ReadBackWaited(FRHIGPUBufferReadback* Readback, uint32 Bytes, void* Into)
{
	if (!Readback || Bytes == 0) return false;
	WaitForReadback(*Readback);
	const void* Data = Readback->Lock(Bytes);
	if (!Data) return false;
	FMemory::Memcpy(Into, Data, Bytes);
	Readback->Unlock();
	return true;
}

FFacadeKitShape KitShape(const UCSCityFacadeKit& Kit, bool bAttachments)
{
	FFacadeKitShape Shape;
	Shape.Bay = FMath::Max(double(Kit.BayWidth), 50.0);
	Shape.Storey = UCSCityFacadeKit::StoreyCm(&Kit);
	Shape.Ground = Kit.GroundStoreyHeight > 0.0f ? FMath::Max(double(Kit.GroundStoreyHeight), 100.0) : 0.0;
	Shape.WindowChance = FMath::Clamp(double(Kit.WindowChance), 0.0, 1.0);
	Shape.SideWindowChance = Kit.SideWindowChance < 0.0f ? Shape.WindowChance : FMath::Clamp(double(Kit.SideWindowChance), 0.0, 1.0);
	Shape.BackWindowChance = Kit.BackWindowChance < 0.0f ? Shape.WindowChance : FMath::Clamp(double(Kit.BackWindowChance), 0.0, 1.0);
	Shape.GroundWindowChance = FMath::Clamp(double(Kit.GroundWindowChance), 0.0, 1.0);
	Shape.ColumnGroup = FMath::Clamp(Kit.ColumnGroup, 1, 8);
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		const FCSCityFacadeModule& Module = Kit.Module(Slot);
		const FBox Box = Module.Mesh ? Module.Mesh->GetBoundingBox() : FBox(ForceInit);
		if (!Box.IsValid) continue;
		Shape.bHas[Slot] = true;
		// The pipes' pieces are placed by frames of their own: never turned.
		Shape.Turns[Slot] = Slot >= FacadePipeSlot ? 0 : Module.QuarterTurns & 3;
		Shape.Bounds[Slot] = TurnedBox(Box, Shape.Turns[Slot]);
	}
	const FCSCityFacadePipes& Pipes = Kit.Pipes;
	Shape.PipeChance = FMath::Clamp(Pipes.Chance, 0.0f, 1.0f);
	Shape.PipeBranchChance = FMath::Clamp(Pipes.BranchChance, 0.0f, 1.0f);
	Shape.PipeFullHeightChance = FMath::Clamp(Pipes.FullHeightChance, 0.0f, 1.0f);
	Shape.PipeFromBaseChance = FMath::Clamp(Pipes.FromBaseChance, 0.0f, 1.0f);
	Shape.PipeDiameter = FMath::Max(double(Pipes.Diameter), 4.0);
	Shape.PipeThinDiameter = FMath::Max(double(Pipes.ThinDiameter), 4.0);
	Shape.PipeCompanions = FMath::Clamp(Pipes.Companions, 0, 2);
	Shape.PipeBranchHeight = FMath::Max(double(Pipes.BranchHeight), 0.0);
	Shape.PipeBranchBays = FMath::Clamp(Pipes.BranchBays, 1, 8);
	Shape.PipeBracketEvery = FMath::Max(double(Pipes.BracketEvery), 50.0);
	Shape.bPlacedByOrigin = Kit.bPlacedByOrigin;
	if (Shape.bHas[int32(EFacadeSlot::Parapet)]) Shape.Parapet = Shape.Bounds[int32(EFacadeSlot::Parapet)].GetSize().Z;
	Shape.OverhangChance = FMath::Clamp(Kit.OverhangChance, 0.0f, 1.0f);
	Shape.OverhangBays = FMath::Clamp(Kit.OverhangBays, 1, 4);
	Shape.ColumnEvery = FMath::Clamp(Kit.ColumnEvery, 1, 16);
	Shape.ColumnInset = FMath::Max(double(Kit.ColumnInset), 0.0);
	Shape.PlinthSink = Shape.bHas[int32(EFacadeSlot::Plinth)] ? FMath::Max(double(Kit.PlinthSink), 0.0) : 0.0;
	Shape.PlatformDepth = FMath::Max(double(Kit.PlatformDepth), 0.0);
	Shape.PlatformMinDrop = FMath::Max(double(Kit.PlatformMinDrop), 0.0);
	Shape.StairEvery = FMath::Clamp(Kit.StairEvery, 1, 32);
	const float Weights[5] = { Kit.BoxWeight, Kit.LWeight, Kit.UWeight, Kit.TWeight, Kit.CourtyardWeight };
	for (int32 K = 0; K < 5; K++) Shape.ShapeWeights[K] = FMath::Max(Weights[K], 0.0f);
	Shape.SetbackChance = FMath::Clamp(Kit.SetbackChance, 0.0f, 1.0f);
	Shape.PodiumChance = FMath::Clamp(Kit.PodiumChance, 0.0f, 1.0f);
	Shape.MinSetbackStoreys = FMath::Max(Kit.MinSetbackStoreys, 2);
	if (bAttachments && Kit.Attachments.Num() > 0) Shape.Attach = AttachKit(Kit, Shape);
	return Shape;
}

uint64 HashKitShape(const UCSCityFacadeKit& Kit, const FFacadeKitShape& Shape)
{
	FXxHash64Builder Hash;
	// The pipes' slots and numbers only for a kit with pipes, so that kits without them hash as before.
	const int32 Hashed = Shape.HasPipes() ? FacadeSlots : FacadePipeSlot;
	for (int32 Slot = 0; Slot < Hashed; Slot++)
	{
		const UStaticMesh* Mesh = Shape.bHas[Slot] ? Kit.Module(Slot).Mesh.Get() : nullptr;
		Hash.Update(&Mesh, sizeof(Mesh));
		Hash.Update(&Shape.Turns[Slot], sizeof(int32));
		if (Shape.bHas[Slot]) Hash.Update(&Shape.Bounds[Slot], sizeof(FBox));
	}
	if (Shape.HasPipes())
	{
		for (const float Value : { Shape.PipeChance, Shape.PipeBranchChance, Shape.PipeFullHeightChance, Shape.PipeFromBaseChance }) Hash.Update(&Value, sizeof(Value));
		for (const double Value : { Shape.PipeDiameter, Shape.PipeThinDiameter, Shape.PipeBranchHeight, Shape.PipeBracketEvery }) Hash.Update(&Value, sizeof(Value));
		for (const int32 Value : { Shape.PipeCompanions, Shape.PipeBranchBays }) Hash.Update(&Value, sizeof(Value));
	}
	// Placing by the origin only for a kit that does, so that the others hash as before.
	if (Shape.bPlacedByOrigin)
	{
		const uint8 Mark = 0x0B;
		Hash.Update(&Mark, sizeof(Mark));
	}
	for (const double Value : { Shape.Bay, Shape.Storey, Shape.Ground, Shape.WindowChance, Shape.GroundWindowChance, Shape.ColumnInset, Shape.PlinthSink, Shape.PlatformDepth, Shape.PlatformMinDrop }) Hash.Update(&Value, sizeof(Value));
	// The sides' and back's own odds only where they differ, so that kits without them hash as before.
	if (Shape.SideWindowChance != Shape.WindowChance || Shape.BackWindowChance != Shape.WindowChance) for (const double Value : { Shape.SideWindowChance, Shape.BackWindowChance }) Hash.Update(&Value, sizeof(Value));
	Hash.Update(&Shape.ColumnGroup, sizeof(Shape.ColumnGroup));
	Hash.Update(Shape.ShapeWeights, sizeof(Shape.ShapeWeights));
	for (const float Value : { Shape.SetbackChance, Shape.PodiumChance, Shape.OverhangChance }) Hash.Update(&Value, sizeof(Value));
	for (const int32 Value : { Shape.MinSetbackStoreys, Shape.OverhangBays, Shape.ColumnEvery, Shape.StairEvery }) Hash.Update(&Value, sizeof(Value));
	// The attachments as the passes read them: any change to a piece's data or a module's regions comes through here.
	const FFacadeAttachKit& Attach = Shape.Attach;
	Hash.Update(Attach.PiecesF.GetData(), Attach.PiecesF.Num() * sizeof(FVector4f));
	Hash.Update(Attach.PiecesU.GetData(), Attach.PiecesU.Num() * sizeof(FUintVector4));
	Hash.Update(Attach.Tris.GetData(), Attach.Tris.Num() * sizeof(FVector4f));
	Hash.Update(Attach.Regions.GetData(), Attach.Regions.Num() * sizeof(FUintVector4));
	Hash.Update(Attach.SlotRegions, sizeof(Attach.SlotRegions));
	Hash.Update(Attach.Meshes.GetData(), Attach.Meshes.Num() * sizeof(UStaticMesh*));
	Hash.Update(&Attach.Density, sizeof(Attach.Density));
	return Hash.Finalize().Hash;
}

float FacadeCornerWidth(const FFacadeKitShape& Shape, ECSCityCornerStyle Style)
{
	return CSCityFacade_CornerWidth(CSCityFacade_Constants(Shape), int32(Style));
}

int32 FacadeCornerBays(float Corner, float Cell)
{
	if (Corner <= 0.0f || Corner * (1.0f + FacadeEatSlack) < FacadeEatFrom * Cell) return 0;
	const float Bays = FMath::FloorToFloat(Corner / Cell + (0.5f + FacadeEatSlack));
	return FMath::IsFinite(Bays) ? int32(FMath::Clamp(Bays, 1.0f, float(FacadeMaxBays))) : 1;
}

int32 FacadeLeastBays(const FFacadeKitShape& Shape, float Corner, float Length)
{
	// The count rounded (CSCityFacade.usf's FacadeRoundCount: halves up, put right by products), then MassLeastGrid's walk along an axis.
	const float Bay = float(Shape.Bay);
	if (!FMath::IsFinite(Length) || !(Bay > 0.0f)) return 0;
	const float Guess = FMath::FloorToFloat(Length / Bay + 0.5f);
	int32 N = FMath::IsFinite(Guess) ? int32(FMath::Clamp(Guess, 0.0f, float(FacadeMaxBays + 1))) : 0;
	if ((float(N) + 0.5f) * Bay <= Length) N++;
	if ((float(N) - 0.5f) * Bay > Length) N--;
	N = FMath::Clamp(N, 1, FacadeMaxBays);
	for (int32 Step = 0; Step < FacadeLeastSteps; Step++)
	{
		const int32 Least = FacadeMinWall + 2 * FacadeCornerBays(Corner, Length / float(N));
		if (N >= Least) return N;
		if (Least > FacadeMaxBays || !(float(Least) * Bay * FacadeLeastBay <= Length)) return 0;
		N = Least;
	}
	return 0;
}

float FacadeLeastSize(const FFacadeKitShape& Shape, ECSCityCornerStyle Style)
{
	// A style the kit has no piece for: its own corner (MassVertexStyle).
	float Corner = FacadeCornerWidth(Shape, Style);
	if (Corner <= 0.0f) Corner = FacadeCornerWidth(Shape, ECSCityCornerStyle::Auto);
	const float Bay = float(Shape.Bay);
	auto Fits = [&Shape, Corner, Bay](float Length) { return float(FacadeMinWall) * Bay * FacadeLeastBay <= Length && FacadeLeastBays(Shape, Corner, Length) > 0; };
	// From Most bays of MASS_LEAST_BAY of the kit's up (FACADE_MIN_WALL and twice what a corner takes off bays that narrow) every length fits:
	// no count the walk comes to is past Most, so none has bays narrower than that or needs more. Under it whether a length fits changes only
	// where the rounded count does, what a corner takes off a count's bays, or whether a count's bays are MASS_LEAST_BAY of the kit's: each
	// such length is looked at, and the middle of each run between two.
	const int32 Most = FacadeMinWall + 2 * FacadeCornerBays(Corner, Bay * FacadeLeastBay);
	TArray<float, TInlineAllocator<256>> Edges;
	for (int32 N = 1; N <= Most + 1; N++)
	{
		Edges.Add((float(N) - 0.5f) * Bay);
		Edges.Add(float(N) * Bay * FacadeLeastBay);
		if (Corner <= 0.0f) continue;
		Edges.Add(float(N) * Corner * (1.0f + FacadeEatSlack) / FacadeEatFrom);
		for (int32 Bays = 2; Bays <= Most / 2 + 2; Bays++) Edges.Add(float(N) * Corner / (float(Bays) - 0.5f - FacadeEatSlack));
	}
	Edges.Sort();
	float Short = 0.0f;
	for (int32 I = 0; I < Edges.Num(); I++)
	{
		if (!Fits(Edges[I])) Short = FMath::Max(Short, Edges[I]);
		if (I + 1 < Edges.Num() && !Fits((Edges[I] + Edges[I + 1]) * 0.5f)) Short = FMath::Max(Short, Edges[I + 1]);
	}
	return Short + 0.25f;
}

FFacadeBuilding LotBuilding(const FLot& Lot)
{
	FFacadeBuilding Building;
	Building.Block = LotBlock(Lot);
	Building.Seed = uint32(Lot.Id ^ (Lot.Id >> 32));
	Building.Drop = Lot.Drop;
	Building.DropX = Lot.DropX;
	Building.DropY = Lot.DropY;
	Building.FrontRoom = Lot.FrontRoom;
	Building.Cells = Lot.Cells;
	return Building;
}

uint32 FFacadeLayout::Modules() const
{
	uint32 Sum = 0;
	for (const uint32 Count : Counts) Sum += Count;
	return Sum;
}

namespace
{
// A job that puts Buildings together with Banks (a kit's tables a bank, the write's own kit first), relative to the origin, for whoever
// waits for it (tests, tools): nothing lands anywhere.
TSharedRef<FFacadeJob> CSCityFacade_WaitedJob(TConstArrayView<TSharedRef<const FFacadeKitTables>> Banks, TConstArrayView<FFacadeBuilding> Buildings, const TSharedPtr<FFacadeFieldGpu>& Field,
	const FFacadeCellsIn& Cells = FFacadeCellsIn())
{
	const TSharedRef<FFacadeJob> Job = MakeShared<FFacadeJob>();
	CSCityFacade_Inputs(Buildings, FVector::ZeroVector, Cells, *Job);
	Job->SetBanks(Banks);
	Job->Field = Field;
	Job->Gpu = MakeShared<FFacadeGpu>();
	Job->Serial = 1;
	Job->Gpu->Latest = 1;
	// Its rows are a page of its own with one key, which no component draws.
	Job->PageGpu = MakeShared<FFacadePageGpu>();
	Job->Meshes.SetNum(Banks.Num() * FacadeAllSlots);
	Job->FamilyIds.SetNum(Banks.Num() * FacadeAllSlots);
	for (int32 Family = 0; Family < Job->FamilyIds.Num(); Family++) Job->FamilyIds[Family] = Family;
	Job->bReadMass = true;
	return Job;
}

// Kit as every bank of a write with StyleKits style kits (so that each building votes as in such a write, and is put together from Kit).
TArray<TSharedRef<const FFacadeKitTables>> CSCityFacade_SameKit(const FFacadeKitShape& Kit, int32 StyleKits)
{
	const TSharedRef<FFacadeKitTables> Tables = MakeShared<FFacadeKitTables>();
	Tables->Shape = Kit;
	TArray<TSharedRef<const FFacadeKitTables>> Banks;
	for (int32 Bank = 0; Bank <= FMath::Clamp(StyleKits, 0, ACSCityFieldActor::MaxBuildingStyle); Bank++) Banks.Add(Tables);
	return Banks;
}

// Runs the count graph and waits for what it reads back (each bank's counts, stats and the massing); with bModules, the modules graph too,
// and waits for the rows and attachments of Job's ReadBank (ReadBackWaited; a copy that could not be read leaves what was there). Not
// through Look and WaitUntilLanded: it waits for the counts alone, and runs the modules graph itself, only when asked, reading ReadBank's.
void CSCityFacade_RunWaited(const TSharedRef<FFacadeJob>& Job, bool bModules)
{
	if (Job->NumBuildings() == 0) return;
	ENQUEUE_RENDER_COMMAND(CSCityFacadeWaited)([Job, bModules](FRHICommandListImmediate& RHICmdList)
	{
		CSCityFacade_RunCount(RHICmdList, *Job);
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		bool bParsed = false;
		for (int32 Round = 0; Round < 1000 && !bParsed && Job->State.load() == 0; Round++)
		{
			bParsed = CSCityFacade_ParseCounts(*Job);
			if (!bParsed) FPlatformProcess::Sleep(0.001f);
		}
		if (!bParsed || !bModules) return;
		CSCityFacade_RunModules(RHICmdList, *Job);
		Job->State.store(1);
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
		{
			if (!Job->RowsReadback[Slot]) continue;
			const uint32 Rows = Job->LandCounts[Job->ReadBank * FacadeAllSlots + Slot] * CS_GPU_INSTANCED_ROW_FLOAT4S;
			Job->Rows[Slot].SetNumUninitialized(int32(Rows));
			ReadBackWaited(Job->RowsReadback[Slot], Rows * sizeof(FVector4f), Job->Rows[Slot].GetData());
		}
		if (Job->AttachReadback[0])
		{
			const uint32 Total = Job->AttachTotal;
			Job->AttachCandF.SetNumZeroed(int32(Total * 3u));
			Job->AttachCandU.SetNumZeroed(int32(Total));
			Job->AttachState.SetNumZeroed(int32(Total));
			ReadBackWaited(Job->AttachReadback[0], Total * 3u * uint32(sizeof(FVector4f)), Job->AttachCandF.GetData());
			ReadBackWaited(Job->AttachReadback[1], Total * uint32(sizeof(FUintVector4)), Job->AttachCandU.GetData());
			ReadBackWaited(Job->AttachReadback[2], Total * uint32(sizeof(uint32)), Job->AttachState.GetData());
		}
		// The instances written to each attachment mesh: their cursors.
		if (Job->CursorReadback)
		{
			TArray<uint32> Cursors;
			Cursors.SetNumZeroed(Job->NumBanks() * FacadeAllSlots);
			ReadBackWaited(Job->CursorReadback, uint32(Cursors.Num()) * sizeof(uint32), Cursors.GetData());
			for (int32 Slot = 0; Slot < FacadeAttachSlots; Slot++) Job->AttachWritten[Slot] = Cursors[Job->ReadBank * FacadeAllSlots + FacadeSlots + Slot];
		}
	});
	FlushRenderingCommands();
}

// Each building's massing as the job drew it (none for one with no box), as bank StyleBank of StyleKits style kits has it: a building that
// voted for another bank's style has no tiers there (StyleKits 0: every building is the write's).
TArray<FFacadeMassing> CSCityFacade_BankMassing(const FFacadeJob& Job, TConstArrayView<FFacadeBuilding> Buildings, int32 StyleBank, int32 StyleKits)
{
	TArray<FFacadeMassing> Out;
	Out.SetNum(Buildings.Num());
	int32 Row = 0;
	for (int32 Index = 0; Index < Buildings.Num(); Index++)
	{
		const FBlock& Block = Buildings[Index].Block;
		if (!FacadeTakes(Block)) continue;
		if (Row + 4 <= Job.Mass.Num())
		{
			Out[Index] = CSCityFacade_Massing(&Job.Mass[Row], Job.MassCells);
			if (StyleKits > 0 && Out[Index].Style != StyleBank) Out[Index].Tiers.Reset();
		}
		Row += 4;
	}
	return Out;
}
}

FFacadeLayout LayoutFacade(const FFacadeKitShape& Kit, const FFacadeBuilding& Building, const TSharedPtr<FFacadeFieldGpu>& Field, int32 StyleBank, int32 StyleKits,
	TConstArrayView<FFacadeBuilding> Others, const FFacadeCellsIn& Cells)
{
	FFacadeLayout Out;
	TArray<FFacadeBuilding> All;
	All.Add(Building);
	All.Append(Others.GetData(), Others.Num());
	const TArray<TSharedRef<const FFacadeKitTables>> Banks = CSCityFacade_SameKit(Kit, StyleKits);
	const TSharedRef<FFacadeJob> Job = CSCityFacade_WaitedJob(Banks, All, Field, Cells);
	if (Job->NumBuildings() == 0) return Out;
	const int32 Bank = FMath::Clamp(StyleBank, 0, Banks.Num() - 1);
	Job->ReadBank = Bank;
	CSCityFacade_RunWaited(Job, /*bModules*/ true);
	const TArray<FFacadeMassing> Massing = CSCityFacade_BankMassing(*Job, All, Bank, Banks.Num() - 1);
	if (Massing.Num() > 0) Out.Massing = Massing[0];
	const FBlock& Block = Building.Block;
	const FVector2D Front = Block.Front.GetSafeNormal();
	const FVector2D AxisX(Front.Y, -Front.X);
	// The kept pieces of this bank's buildings (state 2; 0 is a run's unused end), in the building's frame.
	auto ToBuilding = [&Block, &Front, &AxisX](const FVector& P) { const FVector2D D(P - Block.Base); return FVector(D.Dot(AxisX), D.Dot(Front), P.Z - Block.Base.Z); };
	auto IsBank = [&Job, Bank](uint32 Index) { return Job->Mass.IsValidIndex(int32(Index) * 4 + 1) && Job->Mass[int32(Index) * 4 + 1].Z == uint32(Bank); };
	for (int32 K = 0; K < Job->AttachState.Num(); K++)
	{
		if (!IsBank(Job->AttachCandU[K].Y)) continue;
		if (Job->AttachState[K] != 0u) Out.AttachCandidates++;
		if (Job->AttachState[K] != 2u) continue;
		const FVector4f& F0 = Job->AttachCandF[K * 3];
		const FVector4f& F1 = Job->AttachCandF[K * 3 + 1];
		const FVector4f& F2 = Job->AttachCandF[K * 3 + 2];
		const FVector2D Into(F0.W, F1.W);
		FFacadeAttachmentPlaced& Placed = Out.Attachments.AddDefaulted_GetRef();
		const int32 Piece = int32(Job->AttachCandU[K].X);
		Placed.Entry = Kit.Attach.Entries.IsValidIndex(Piece) ? Kit.Attach.Entries[Piece] : INDEX_NONE;
		Placed.Anchor = ToBuilding(FVector(F2.X, F2.Y, F2.Z));
		Placed.Out = -FVector(Into.Dot(AxisX), Into.Dot(Front), 0.0);
		Placed.Centre = ToBuilding(FVector(F0.X, F0.Y, F0.Z));
		Placed.Half = FVector(F1.X, F1.Y, F1.Z);
		Placed.Clearance = F2.W;
	}
	FMemory::Memcpy(Out.AttachWritten, Job->AttachWritten, sizeof(Out.AttachWritten));
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		Out.Counts[Slot] = Job->Results.IsValidIndex(Bank) ? Job->Results[Bank].Counts[Slot] : 0u;
		const TArray<FVector4f>& Rows = Job->Rows[Slot];
		const FBox& Bounds = Kit.Bounds[Slot];
		for (int32 Row = 0; Row + CS_GPU_INSTANCED_ROW_FLOAT4S <= Rows.Num(); Row += CS_GPU_INSTANCED_ROW_FLOAT4S)
		{
			const FVector X(Rows[Row]), Y(Rows[Row + 1]), Z(Rows[Row + 2]), O(Rows[Row + 3]);
			FBox Box(ForceInit);
			for (int32 Corner = 0; Corner < 8; Corner++)
			{
				const FVector M((Corner & 1) ? Bounds.Max.X : Bounds.Min.X, (Corner & 2) ? Bounds.Max.Y : Bounds.Min.Y, (Corner & 4) ? Bounds.Max.Z : Bounds.Min.Z);
				const FVector P = X * M.X + Y * M.Y + Z * M.Z + O - Block.Base;
				Box += FVector(FVector2D(P).Dot(AxisX), FVector2D(P).Dot(Front), P.Z);
			}
			Out.Boxes[Slot].Add(Box);
		}
	}
	auto Count = [&Out](EFacadeSlot Slot) { return Out.Counts[int32(Slot)]; };
	Out.Doors = Count(EFacadeSlot::Door);
	Out.GroundCells = Count(EFacadeSlot::GroundWall) + Count(EFacadeSlot::GroundWindow) + Out.Doors;
	Out.FacadeCells = Count(EFacadeSlot::Wall) + Count(EFacadeSlot::Window) + Out.GroundCells;
	Out.Corners = Count(EFacadeSlot::Corner);
	Out.InnerCorners = Count(EFacadeSlot::CornerInner);
	Out.Parapets = Count(EFacadeSlot::Parapet);
	Out.Roofs = Count(EFacadeSlot::Roof);
	Out.RoofCorners = Count(EFacadeSlot::RoofCorner);
	Out.Soffits = Count(EFacadeSlot::Soffit);
	Out.Columns = Count(EFacadeSlot::Column);
	Out.Plinths = Count(EFacadeSlot::Plinth);
	Out.PlinthCorners = Count(EFacadeSlot::PlinthCorner);
	Out.Platforms = Count(EFacadeSlot::Platform);
	Out.Stairs = Count(EFacadeSlot::Stair);
	if (Out.Boxes[int32(EFacadeSlot::Door)].Num() > 0 && Out.Massing.GridX > 0)
	{
		const double Middle = Out.Boxes[int32(EFacadeSlot::Door)][0].GetCenter().X;
		Out.DoorCell = FMath::Clamp(FMath::FloorToInt32((Middle + 0.5 * Block.Width) / (Block.Width / Out.Massing.GridX)), 0, Out.Massing.GridX - 1);
	}
	double Far = TNumericLimits<double>::Lowest();
	for (const FBox& Box : Out.Boxes[int32(EFacadeSlot::Platform)]) Far = FMath::Max(Far, Box.Max.Y);
	if (Out.Platforms > 0)
	{
		const double Rim = Kit.bHas[int32(EFacadeSlot::Plinth)] && Kit.Bounds[int32(EFacadeSlot::Plinth)].IsValid ? Kit.Bounds[int32(EFacadeSlot::Plinth)].GetSize().Y : 0.0;
		Out.PlatformDepth = Far + Rim - 0.5 * Block.Depth;
	}
	return Out;
}

FFacadeMassing MassFacade(const FFacadeKitShape& Kit, const FFacadeBuilding& Building, const TSharedPtr<FFacadeFieldGpu>& Field, int32 StyleBank, int32 StyleKits)
{
	// The count graph alone (MassFacades): the massing LayoutFacade reads back is the count graph's too, and the modules graph after it
	// leaves it be. One building in, one massing out (none for one with no box).
	const TArray<FFacadeMassing> Massing = MassFacades(Kit, TConstArrayView<FFacadeBuilding>(&Building, 1), Field, StyleBank, StyleKits);
	return Massing.Num() > 0 ? Massing[0] : FFacadeMassing();
}

TArray<FFacadeMassing> MassFacades(const FFacadeKitShape& Kit, TConstArrayView<FFacadeBuilding> Buildings, const TSharedPtr<FFacadeFieldGpu>& Field, int32 StyleBank, int32 StyleKits,
	const FFacadeCellsIn& Cells)
{
	const TArray<TSharedRef<const FFacadeKitTables>> Banks = CSCityFacade_SameKit(Kit, StyleKits);
	const TSharedRef<FFacadeJob> Job = CSCityFacade_WaitedJob(Banks, Buildings, Field, Cells);
	// Only the massing: the count graph draws it and reads it back; nothing is written.
	CSCityFacade_RunWaited(Job, /*bModules*/ false);
	return CSCityFacade_BankMassing(*Job, Buildings, FMath::Clamp(StyleBank, 0, Banks.Num() - 1), Banks.Num() - 1);
}

TArray<FFacadeBankResult> FacadeBanksForTest(TConstArrayView<FFacadeKitShape> Banks, TConstArrayView<FFacadeBuilding> Buildings, const TSharedPtr<FFacadeFieldGpu>& Field, TArray<FFacadeMassing>* OutMassing)
{
	TArray<TSharedRef<const FFacadeKitTables>> Tables;
	for (const FFacadeKitShape& Shape : Banks.Slice(0, FMath::Min(Banks.Num(), FacadeMaxBanks)))
	{
		const TSharedRef<FFacadeKitTables> One = MakeShared<FFacadeKitTables>();
		One->Shape = Shape;
		Tables.Add(One);
	}
	if (Tables.Num() == 0) return {};
	const TSharedRef<FFacadeJob> Job = CSCityFacade_WaitedJob(Tables, Buildings, Field);
	CSCityFacade_RunWaited(Job, /*bModules*/ false);
	if (OutMassing) *OutMassing = CSCityFacade_BankMassing(*Job, Buildings, 0, 0);
	return Job->Results;
}

void FacadeShapesForTest(const FFacadeKitShape& Kit, TConstArrayView<FFacadeBuilding> Buildings, const FFacadeShapesOut& Shapes, const FFacadeCellsIn& Cells)
{
	WriteFacadeShapes(nullptr, FVector::ZeroVector, CSCityFacade_SameKit(Kit, 0), Buildings, Shapes, Cells);
	FlushRenderingCommands();
}

// A test's shapes on the GPU (FacadeCellsForTest), let go on the render thread.
struct FFacadeCellsForTestPool
{
	TRefCountPtr<FRDGPooledBuffer> Buffer;
	uint32 Words = 0;

	~FFacadeCellsForTestPool()
	{
		// ENQUEUE_RENDER_COMMAND declares its tag first: a statement of its own, never an if's body.
		if (!Buffer.IsValid() || IsInRenderingThread()) return;
		ENQUEUE_RENDER_COMMAND(CSCityFacadeCellsForTestRelease)([Gone = MoveTemp(Buffer)](FRHICommandListImmediate&) mutable { Gone.SafeRelease(); });
	}
};

FFacadeCellsIn FacadeCellsForTest(TArray<uint32>&& Words, const FVector2D& Origin, double Storey)
{
	const TSharedRef<FFacadeCellsForTestPool> Held = MakeShared<FFacadeCellsForTestPool>();
	ENQUEUE_RENDER_COMMAND(CSCityFacadeCellsForTest)([Held, Words = MoveTemp(Words)](FRHICommandListImmediate& RHICmdList)
	{
		if (Words.Num() == 0) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.CellsForTest"));
		const FRDGBufferRef Pool = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(Words.Num())), TEXT("CSCityFacade.CellsForTest"));
		GraphBuilder.QueueBufferUpload(Pool, Words.GetData(), Words.Num() * sizeof(uint32));
		GraphBuilder.QueueBufferExtraction(Pool, &Held->Buffer);
		Held->Words = uint32(Words.Num());
		GraphBuilder.Execute();
	});
	FlushRenderingCommands();
	FFacadeCellsIn Out;
	Out.Origin = Origin;
	Out.Storey = Storey;
	Out.Get = [Held](TRefCountPtr<FRDGPooledBuffer>& OutCells, uint32& OutWords)
	{
		OutCells = Held->Buffer;
		OutWords = Held->Words;
		return OutCells.IsValid() && OutWords > 0u;
	};
	return Out;
}

int64 FacadePreparesForTest()
{
	return GCSCityFacade_Prepares.load(std::memory_order_relaxed);
}

TSharedRef<FFacadePage> MakeFacadePage(FFacadePageSetup Setup)
{
	return MakeShared<FFacadePage>(MoveTemp(Setup));
}

EFacadeKeyState FacadeKeyState(const FFacadePage& Page, const FIntPoint& Key)
{
	const FFacadePage::FKey* Held = Page.Keys.Find(Key);
	if (!Held) return EFacadeKeyState::None;
	if (Held->Gpu->InFlight > 0) return EFacadeKeyState::Pending;
	return Held->bWritten ? EFacadeKeyState::Written : EFacadeKeyState::None;
}

bool FacadePagePending(const FFacadePage& Page)
{
	if (Page.Removals->InFlight > 0) return true;
	for (const TPair<FIntPoint, FFacadePage::FKey>& Pair : Page.Keys) if (Pair.Value.Gpu->InFlight > 0) return true;
	return false;
}

int32 FacadePageKeys(const FFacadePage& Page)
{
	return Page.Keys.Num();
}

uint32 FacadeKeyLandings(const FFacadePage& Page, const FIntPoint& Key)
{
	const FFacadePage::FKey* Held = Page.Keys.Find(Key);
	return Held ? Held->Landings : 0u;
}

TArray<UCSGpuInstancedMeshComponent*> FacadePageComponents(const FFacadePage& Page)
{
	TArray<UCSGpuInstancedMeshComponent*> Out;
	for (const TPair<int32, FFacadePage::FFamily>& Pair : Page.Families) if (UCSGpuInstancedMeshComponent* Component = Pair.Value.Component.Get()) Out.Add(Component);
	return Out;
}

TArray<FFacadeFamilyForTest> FacadePageFamiliesForTest(const FFacadePage& Page)
{
	TArray<int32> Ids;
	Page.Families.GetKeys(Ids);
	Ids.Sort();
	TArray<FFacadeFamilyForTest> Out;
	for (const int32 Id : Ids)
	{
		const FFacadePage::FFamily& Family = Page.Families.FindChecked(Id);
		FFacadeFamilyForTest& One = Out.AddDefaulted_GetRef();
		One.Bank = Family.Bank;
		One.Slot = Family.Slot;
		One.Mesh = Family.Mesh.Get();
		One.Component = Family.Component.Get();
	}
	return Out;
}

void WriteFacade(FFacadePage& Page, const FIntPoint& Key, const FVector& Origin, TConstArrayView<TSharedRef<const FFacadeKitTables>> KitBanks, TConstArrayView<FFacadeBuilding> Buildings,
	TFunction<void(TConstArrayView<FFacadeMassing>)> OnMassing, const FFacadeShapesOut& Shapes, const FFacadeCellsIn& Cells)
{
	AActor* Owner = Page.Setup.Owner.Get();
	if (Page.bReleased || Page.bRetired || KitBanks.Num() == 0 || !IsValid(Owner))
	{
		// CityEditGpu item 15: the ground floors asked for are written all the same (their room in the pool is these plots' now).
		if (KitBanks.Num() > 0) WriteFacadeShapes(IsValid(Owner) ? Owner->GetWorld() : nullptr, Page.Setup.bManyKeys ? Page.Setup.Origin : Origin, KitBanks, Buildings, Shapes, Cells);
		return;
	}
	FFacadePage::FKey& Held = Page.Keys.FindOrAdd(Key);
	const int32 Banks = FMath::Min(KitBanks.Num(), FacadeMaxBanks);
	const TSharedRef<FFacadeJob> Job = MakeShared<FFacadeJob>();
	// Several keys: every key's rows are relative to the page's origin.
	CSCityFacade_Inputs(Buildings, Page.Setup.bManyKeys ? Page.Setup.Origin : Origin, Cells, *Job);
	Job->SetBanks(KitBanks.Slice(0, Banks));
	if (const ACSCityFieldActor* Field = ACSCityFieldActor::Find(Owner->GetWorld())) Job->Field = Field->GpuField();
	Job->Gpu = Held.Gpu;
	Job->Serial = Held.Gpu->Latest.fetch_add(1, std::memory_order_acq_rel) + 1u;
	Job->Page = Page.AsShared();
	Job->PageGpu = Page.Gpu;
	Job->Key = Key;
	Job->bManyKeys = Page.Setup.bManyKeys;
	if (Page.Setup.bFollowParent && Page.Setup.Parent.IsValid()) Job->ParentAtWrite = Page.Setup.Parent->GetComponentTransform();
	Job->bReadMass = bool(OnMassing);
	Job->OnMassing = MoveTemp(OnMassing);
	Job->Shapes = Shapes;
	// Each bank's slots' meshes where its kit has them, the attachments' when they go on (FFacadeKitTables::Meshes), and their families.
	Job->Meshes.SetNum(Banks * FacadeAllSlots);
	Job->FamilyIds.Init(INDEX_NONE, Banks * FacadeAllSlots);
	for (int32 Bank = 0; Bank < Banks; Bank++)
	{
		for (int32 Slot = 0; Slot < FacadeAllSlots; Slot++)
		{
			UStaticMesh* Mesh = KitBanks[Bank]->Meshes[Slot];
			Job->Meshes[Bank * FacadeAllSlots + Slot] = Mesh;
			Job->FamilyIds[Bank * FacadeAllSlots + Slot] = Page.FamilyFor(Bank, Slot, Mesh);
		}
	}
	// Braced: the macro is more than one statement.
	if (Job->NumBuildings() > 0)
	{
		ENQUEUE_RENDER_COMMAND(CSCityFacadeCount)([Job](FRHICommandListImmediate& RHICmdList) { CSCityFacade_RunCount(RHICmdList, *Job); });
	}
	AddGpuWrite(Job);
}

void WriteFacadeShapes(const UWorld* World, const FVector& Origin, TConstArrayView<TSharedRef<const FFacadeKitTables>> KitBanks, TConstArrayView<FFacadeBuilding> Buildings,
	const FFacadeShapesOut& Shapes, const FFacadeCellsIn& Cells)
{
	if (!Shapes.Pool || Shapes.Count == 0u || KitBanks.Num() == 0) return;
	const TSharedRef<FFacadeJob> Job = MakeShared<FFacadeJob>();
	CSCityFacade_Inputs(Buildings, Origin, Cells, *Job);
	if (Job->NumBuildings() == 0) return;
	Job->SetBanks(KitBanks.Slice(0, FMath::Min(KitBanks.Num(), FacadeMaxBanks)));
	if (const ACSCityFieldActor* Field = World ? ACSCityFieldActor::Find(World) : nullptr) Job->Field = Field->GpuField();
	Job->Shapes = Shapes;
	ENQUEUE_RENDER_COMMAND(CSCityFacadeShapes)([Job](FRHICommandListImmediate& RHICmdList) { CSCityFacade_RunShapes(RHICmdList, *Job); });
}

FFacadeShapePool::~FFacadeShapePool()
{
	// The buffer goes on the render thread, after whatever is queued there (the pool itself may go on any thread). ENQUEUE_RENDER_COMMAND
	// declares its tag first: a statement of its own, never an if's body.
	if (!Buffer.IsValid() || IsInRenderingThread()) return;
	ENQUEUE_RENDER_COMMAND(CSCityFacadeShapesRelease)([Gone = MoveTemp(Buffer)](FRHICommandListImmediate&) mutable { Gone.SafeRelease(); });
}

FRDGBufferRef FFacadeShapePool::Ensure(FRDGBuilder& GraphBuilder, uint32 Needed)
{
	check(IsInRenderingThread());
	if (Buffer.IsValid() && Words >= Needed) return GraphBuilder.RegisterExternalBuffer(Buffer, TEXT("CSCityFacade.Shapes"));
	const uint32 Grown = FMath::Max(FMath::RoundUpToPowerOfTwo(FMath::Max(Needed, 1024u)), Words * 2u);
	FRDGBufferDesc Desc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector4), Grown);
	Desc.Usage |= EBufferUsageFlags::SourceCopy;
	const FRDGBufferRef Made = GraphBuilder.CreateBuffer(Desc, TEXT("CSCityFacade.Shapes"));
	// Zeros: a ground floor never written reads as none (CSCityLotShape.ush's LOT_SHAPE_SET clear).
	AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Made), 0u);
	if (Buffer.IsValid()) AddCopyBufferPass(GraphBuilder, Made, 0, GraphBuilder.RegisterExternalBuffer(Buffer, TEXT("CSCityFacade.ShapesBefore")), 0, uint64(Words) * sizeof(FUintVector4));
	Buffer = GraphBuilder.ConvertToExternalBuffer(Made);
	Words = Grown;
	return Made;
}

FRDGBufferRef FFacadeShapePool::Read(FRDGBuilder& GraphBuilder) const
{
	check(IsInRenderingThread());
	return Buffer.IsValid() ? GraphBuilder.RegisterExternalBuffer(Buffer, TEXT("CSCityFacade.Shapes")) : nullptr;
}

void FFacadeShapePool::WriteForTest(TConstArrayView<FUintVector4> Rows)
{
	if (Rows.Num() == 0) return;
	ENQUEUE_RENDER_COMMAND(CSCityFacadeShapesWriteForTest)([this, Copy = TArray<FUintVector4>(Rows.GetData(), Rows.Num())](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.ShapesWriteForTest"));
		const FRDGBufferRef Pool = Ensure(GraphBuilder, uint32(Copy.Num()));
		const FRDGBufferRef Upload = CreateStructuredBuffer(GraphBuilder, TEXT("CSCityFacade.ShapesForTest"), Copy);
		AddCopyBufferPass(GraphBuilder, Pool, 0, Upload, 0, uint64(Copy.Num()) * sizeof(FUintVector4));
		GraphBuilder.Execute();
	});
	FlushRenderingCommands();
}

TArray<FUintVector4> FFacadeShapePool::ReadForTest() const
{
	TArray<FUintVector4> Out;
	ENQUEUE_RENDER_COMMAND(CSCityFacadeShapesReadForTest)([this, &Out](FRHICommandListImmediate& RHICmdList)
	{
		if (!Buffer.IsValid() || Words == 0) return;
		const uint32 Bytes = Words * sizeof(FUintVector4);
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityFacade.ShapesReadForTest"));
		TUniquePtr<FRHIGPUBufferReadback> Back = MakeUnique<FRHIGPUBufferReadback>(TEXT("CSCityFacade.ShapesReadback"));
		AddEnqueueCopyPass(GraphBuilder, Back.Get(), GraphBuilder.RegisterExternalBuffer(Buffer, TEXT("CSCityFacade.Shapes")), Bytes);
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		Out.SetNumUninitialized(int32(Words));
		if (!ReadBackWaited(Back.Get(), Bytes, Out.GetData())) Out.Reset();
	});
	FlushRenderingCommands();
	return Out;
}

void RemoveFacadeKey(FFacadePage& Page, const FIntPoint& Key)
{
	FFacadePage::FKey Gone;
	if (!Page.Keys.RemoveAndCopyValue(Key, Gone)) return;
	// A write of it on its way comes to nothing.
	Gone.Gpu->Latest.fetch_add(1, std::memory_order_acq_rel);
	// One key, or the last one: everything goes at once, as a city building's components always did.
	if (!Page.Setup.bManyKeys || Page.Keys.Num() == 0)
	{
		Page.Clear();
		return;
	}
	const TSharedRef<FFacadeRemoval> Removal = MakeShared<FFacadeRemoval>();
	Removal->Gpu = Page.Removals;
	Removal->Page = Page.AsShared();
	Removal->PageGpu = Page.Gpu;
	Removal->Key = Key;
	AddGpuWrite(Removal);
}

void RetireFacadePage(FFacadePage& Page)
{
	Page.bRetired = true;
	Page.Supersede();
}

void ReleaseFacadePage(TSharedPtr<FFacadePage>& Page)
{
	if (!Page) return;
	ReleaseFacadePage(*Page);
	Page.Reset();
}

void ReleaseFacadePage(FFacadePage& Page)
{
	Page.Clear();
	Page.bReleased = true;
}

void SetFacadePageHidden(FFacadePage& Page, bool bHidden)
{
	Page.bHidden = bHidden;
	for (TPair<int32, FFacadePage::FFamily>& Pair : Page.Families) if (UCSGpuInstancedMeshComponent* Component = Pair.Value.Component.Get()) Component->SetVisibility(!bHidden);
}

bool FacadePageHidden(const FFacadePage& Page)
{
	return Page.bHidden;
}

void ReleaseFacade(TArray<TObjectPtr<UCSGpuInstancedMeshComponent>>& Components, TSharedPtr<FFacadeGpu>& Gpu)
{
	for (UCSGpuInstancedMeshComponent* Component : Components) if (Component) Component->DestroyComponent();
	Components.Reset();
	ReleaseFacadeGpu(Gpu);
}

void ReleaseFacadeGpu(TSharedPtr<FFacadeGpu>& Gpu)
{
	if (!Gpu) return;
	Gpu->Latest.fetch_add(1, std::memory_order_acq_rel);
	// The buffers go on the render thread, after any write still to run there.
	ENQUEUE_RENDER_COMMAND(CSCityFacadeRelease)([Released = MoveTemp(Gpu)](FRHICommandListImmediate&) mutable { Released.Reset(); });
	Gpu.Reset();
}
}
