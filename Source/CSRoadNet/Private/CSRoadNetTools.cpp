#include "CSRoadNetTools.h"

#include "CSRoadNetworkActor.h"

bool UCSRoadNetTools::ConvertToSplines(ACSRoadNetworkActor* Network)
{
	return Network && Network->ConvertToSplines();
}

AActor* UCSRoadNetTools::ConvertTerrainToLandscape(ACSRoadNetworkActor* Network, UMaterialInterface* Material)
{
	return Network ? Network->ConvertTerrainToLandscape(Material) : nullptr;
}

bool UCSRoadNetTools::SetLotBaseArea(ACSRoadNetworkActor* Network, FVector2D Min, FVector2D Max, bool bSet)
{
	if (!Network) return false;
	Network->Modify();
	Network->Lots.BaseArea = bSet ? FBox2D(Min, Max) : FBox2D(ForceInit);
	return true;
}
