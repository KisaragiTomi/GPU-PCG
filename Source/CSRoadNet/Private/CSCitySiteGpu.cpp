#include "CSCitySiteGpu.h"

#include "ComputeShaderGenerateHelper.h"
#include "CSCityFieldActor.h"
#include "CSCityGround.h"
#include "CSCityTerrace.h"
#include "CSCityTerraceGpu.h"
#include "CSRoadNet.h"
#include "RenderGraphBuilder.h"

namespace CSCity
{
namespace
{
uint32 CSCitySite_Bits(double Value)
{
	const float Single = float(Value);
	uint32 Out = 0;
	FMemory::Memcpy(&Out, &Single, sizeof(Out));
	return Out;
}

FUintVector4 CSCitySite_Row(double A, double B, double C, double D)
{
	return FUintVector4(CSCitySite_Bits(A), CSCitySite_Bits(B), CSCitySite_Bits(C), CSCitySite_Bits(D));
}
}

FSiteGpuInputs GatherSiteInputs(const UWorld* World, const FVector2D& Origin, const FBox2D& Near)
{
	FSiteGpuInputs Out;
	Out.Origin = Origin;
	if (!World) return Out;
	// As the network's plots take them (ACSRoadNetworkActor::BuildBatchBuildings): a field with no terrace reads none.
	const ACSCityFieldActor* Field = ACSCityFieldActor::Find(World);
	if (Field && Field->HasTerraces())
	{
		Out.Terraces = Field->GpuTerraces();
		Out.TerraceStep = Field->TerraceStep;
	}
	// Only the pieces whose clearance reaches Near: what lies further off can bear on nothing the scan sites.
	for (const FGroundPath& Path : GroundLotObstacles(World).Paths)
	{
		FBox2D Around(ForceInit);
		Around += Path.A;
		Around += Path.B;
		if (Near.bIsValid && !Around.ExpandBy(Path.HalfWidth + LotPathClearance).Intersect(Near)) continue;
		if (Out.NumPaths >= SiteMaxPaths)
		{
			Out.CutPaths++;
			continue;
		}
		const FVector2D A = Path.A - Origin;
		const FVector2D B = Path.B - Origin;
		Out.Paths.Add(CSCitySite_Row(A.X, A.Y, B.X, B.Y));
		Out.Paths.Add(CSCitySite_Row(Path.HalfWidth, 0.0, 0.0, 0.0));
		Out.NumPaths++;
	}
	if (Out.CutPaths > 0) UE_LOG(LogCSRoadNet, Warning, TEXT("CSCity site: %d path pieces within reach, only the first %d looked at (SiteMaxPaths)"), Out.NumPaths + Out.CutPaths, SiteMaxPaths);
	return Out;
}

void SetSiteParameters(FRDGBuilder& GraphBuilder, const FSiteGpuInputs& In, FSiteShaderParameters& Out)
{
	// Never an empty buffer: one row of nothing where there is no path.
	static const TArray<FUintVector4> NoPath = { FUintVector4(0u, 0u, 0u, 0u) };
	Out.SitePaths = CSHelper::CreateUploadedStructuredBuffer<FUintVector4>(GraphBuilder, In.NumPaths > 0 ? In.Paths : NoPath, TEXT("CSCitySite.Paths"), false, true).SRV;
	Out.SiteNumPaths = uint32(In.NumPaths);
	const FTerraceBinding Terraces = BindTerraces(GraphBuilder, In.Terraces.Get());
	Out.SiteTerraceTable = Terraces.Table;
	Out.SiteTerracePool = Terraces.Pool;
	Out.SiteTerracePages = Terraces.Pages;
	Out.SiteTerraceOn = In.Terraces ? 1u : 0u;
	Out.SiteTerraceStep = In.TerraceStep;
	// The origin is a whole 64 m page: a whole number of terrace cells.
	Out.SiteOriginTerraceCell = FIntPoint(FMath::RoundToInt32(In.Origin.X / TerraceCellCm), FMath::RoundToInt32(In.Origin.Y / TerraceCellCm));
	Out.SiteSizes = FVector4f(float(LotPathClearance), float(SiteTerraceInset), 0.0f, 0.0f);
}
}
