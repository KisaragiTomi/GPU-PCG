// Where a building on the ground may stand among the world's paths and terraces, decided on the GPU (CityEditGpu wave 9 F8; the user's
// rulings of 2026-11-06 and 11-18: a building's logic and its dirty checks are the GPU's, and the CPU reads no terrace for it). The rule
// every one keeps (the user, 2026-11-18: the batch plots, the streets' plots and the buildings placed by hand alike; the air blocks over the
// streets touch no ground), CSCitySite.ush's CitySite:
//  - Not built (ELotSite::None): a path across it or within its half width and LotPathClearance of it, or a terrace's side through it, so
//    that a path is never built over and a building never straddles a terrace's side.
//  - On a terrace (ELotSite::Terrace): every corner (SiteTerraceInset in from it, towards its middle) and its middle over the same terrace
//    level; its top is the ground there, and what stands there stands on it.
//  - On the ground (ELotSite::Ground): no terrace under any of them, as ever; a footprint of fewer than three corners too.
//  The terraces are the field's cells as ACSCityFieldActor::TerraceAt has them (their sharp corners cut off), as the ground has them.
// What the passes read, one table of both (the paths and terraces table of CityEditGpu_Plan.md 3.4):
//  - The paths: each ACSCityPathActor's pieces, packed afresh for every scan (GatherSiteInputs), only those within reach of where the scan
//    looks, relative to its frame; two rows a piece, as FLotsGpu's. Kept by nobody in between: they are few and small, and the paths' owners
//    are the path actors (the user's ruling of 2026-11-12: no manager; CityEditGpu wave 9, M2).
//  - The terraces: the field's copy on the GPU (ACSCityFieldActor::GpuTerraces), which it keeps.
// A pass includes CSCitySite.ush (its corners as SITE_CORNER) and FSiteShaderParameters, and binds them with SetSiteParameters. Users: the
// buildings placed by hand (CSCityBuildingPrint.h) and the streets' plots (CSCityStreetLotsGpu.h). C1's LotsSite (CSCityLots.usf) is the
// batch plots' copy of the rule. The CPU has none.
// Limits: SiteMaxPaths pieces a scan (past them: left out, counted and logged, as FLotsGpu::SetPaths); SiteMaxCorners corners a footprint.
// Tests: City.SiteGpu, City.BuildingSiteGpu.
#pragma once

#include "CoreMinimal.h"
#include "RenderGraphResources.h"
#include "ShaderParameterMacros.h"

class FRDGBuilder;
class UWorld;

namespace CSCity
{
class FTerraceFieldGpu;

// The shader's SITE_MAX_PATHS, SITE_MAX_CORNERS; how far in from a corner the terraces under a footprint are read.
inline constexpr int32 SiteMaxPaths = 4096;
inline constexpr int32 SiteMaxCorners = 64;
inline constexpr double SiteTerraceInset = 30.0;

// What a site pass reads: the paths within reach of Near, relative to Origin (a whole 64 m page: the pass's frame), and the field's terraces.
struct FSiteGpuInputs
{
	FVector2D Origin = FVector2D::ZeroVector;
	// Two rows a piece: (A, B) relative to Origin, (half width, 0, 0, 0).
	TArray<FUintVector4> Paths;
	int32 NumPaths = 0;
	// Pieces within reach left out past SiteMaxPaths.
	int32 CutPaths = 0;
	// None: no terrace read.
	TSharedPtr<FTerraceFieldGpu> Terraces;
	float TerraceStep = 75.0f;
};

// Game thread: the inputs of a scan in World framed at Origin, looking at Near (world cm; none: everywhere).
FSiteGpuInputs GatherSiteInputs(const UWorld* World, const FVector2D& Origin, const FBox2D& Near);

BEGIN_SHADER_PARAMETER_STRUCT(FSiteShaderParameters, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, SitePaths)
	SHADER_PARAMETER(uint32, SiteNumPaths)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SiteTerraceTable)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, SiteTerracePool)
	SHADER_PARAMETER(FIntVector4, SiteTerracePages)
	SHADER_PARAMETER(uint32, SiteTerraceOn)
	SHADER_PARAMETER(float, SiteTerraceStep)
	SHADER_PARAMETER(FIntPoint, SiteOriginTerraceCell)
	SHADER_PARAMETER(FVector4f, SiteSizes)
END_SHADER_PARAMETER_STRUCT()

// Render thread: In bound for a pass (each pass its own parameters).
void SetSiteParameters(FRDGBuilder& GraphBuilder, const FSiteGpuInputs& In, FSiteShaderParameters& Out);
}
