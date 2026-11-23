#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityPlacementProfile.h"
#include "Engine/StaticMesh.h"

namespace
{
/** The outside of a round corner 400 tall (SM_NC_CornerRound_R300_H400's line): a quarter circle of radius 300 about
 * (300, -300) from (300, 0) round to (0, -300), in Segments facets of two triangles, wound to face out of the building. */
FCSCityPlacementRegion PlacementTestArc(int32 Segments)
{
	FCSCityPlacementRegion Region;
	Region.RegionId = FGuid::NewGuid();
	Region.Label = TEXT("Arc");
	Region.AllowedCategories = { TEXT("Sign") };
	Region.OutwardNormal = FVector(-1, 1, 0).GetSafeNormal();
	for (int32 K = 0; K <= Segments; ++K)
	{
		const double Angle = FMath::DegreesToRadians(90.0 + 90.0 * K / Segments);
		const FVector P(300.0 + 300.0 * FMath::Cos(Angle), -300.0 + 300.0 * FMath::Sin(Angle), 0.0);
		Region.Positions.Add(P);
		Region.Positions.Add(P + FVector(0, 0, 400));
	}
	for (int32 K = 0; K < Segments; ++K)
	{
		Region.Triangles.Add(FIntVector(2 * K, 2 * K + 2, 2 * K + 3));
		Region.Triangles.Add(FIntVector(2 * K, 2 * K + 3, 2 * K + 1));
	}
	return Region;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityPlacementCurvedTest, "PCGPlugins.CSRoadNet.City.Placement.Curved",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityPlacementCurvedTest::RunTest(const FString& Parameters)
{
	auto* Profile = NewObject<UCSCityPlacementProfile>();
	Profile->ProfileId = FGuid::NewGuid();
	Profile->SourceMesh = TSoftObjectPtr<UStaticMesh>(FSoftObjectPath(TEXT("/Engine/BasicShapes/Cube.Cube")));
	Profile->SourceGeometryHash = FString::ChrN(64, TCHAR('a'));
	Profile->State = ECSCityPlacementState::Ready;
	Profile->Regions.Add(PlacementTestArc(1));
	FString Error;
	TestTrue(TEXT("One facet (a cut-off corner) is planar"), Profile->ValidateData(Error));
	Profile->Regions[0] = PlacementTestArc(24);
	TestFalse(TEXT("A round corner is no plane"), Profile->ValidateData(Error));
	Profile->Regions[0].bCurved = true;
	TestTrue(TEXT("A curved patch may be round"), Profile->ValidateData(Error));
	Swap(Profile->Regions[0].Triangles[5].Y, Profile->Regions[0].Triangles[5].Z);
	TestFalse(TEXT("A curved patch's triangle facing into the building"), Profile->ValidateData(Error));
	Profile->Regions[0] = PlacementTestArc(24);
	Profile->Regions[0].bCurved = true;
	Profile->Regions[0].Positions[3].X += 1.0;
	TestTrue(TEXT("A curved patch's vertex off any plane"), Profile->ValidateData(Error));
	Profile->Regions[0].PreferredUp = Profile->Regions[0].OutwardNormal;
	TestFalse(TEXT("Up along the patch's normal"), Profile->ValidateData(Error));
	return true;
}

#endif
