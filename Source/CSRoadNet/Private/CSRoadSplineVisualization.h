#pragma once

#if WITH_EDITOR
#include "CoreMinimal.h"

class FComponentVisualizer;
class FPrimitiveSceneProxy;
class UCSRoadSplineComponent;
class UMaterialInterface;

namespace CSRoadSplineUI
{
FPrimitiveSceneProxy* CreateSceneProxy(UCSRoadSplineComponent* Spline);
TSharedPtr<FComponentVisualizer> MakeVisualizer();
FBoxSphereBounds CalcBounds(const UCSRoadSplineComponent* Spline, const FTransform& LocalToWorld);
void GetUsedMaterials(TArray<UMaterialInterface*>& Materials);
void RegisterPicking();
void UnregisterPicking();
}
#endif
