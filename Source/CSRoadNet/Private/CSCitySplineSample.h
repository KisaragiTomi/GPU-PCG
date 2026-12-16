// The city's spline actors as the CPU reads them for the GPU's inputs: a street's centre line, an alley region's small roads, a path's
// pieces, each a spline's points about 2 m apart.
#pragma once

#include "CoreMinimal.h"
#include "Components/SplineComponent.h"

namespace CSCity
{
// A spline's points about 2 m apart (at most 4097, both ends always), world space, from From to To along it (cm).
inline TArray<FVector> SampleSpline(const USplineComponent& Spline, double From, double To)
{
	TArray<FVector> Points;
	const int32 Steps = FMath::Clamp(FMath::CeilToInt32((To - From) / 200.0), 1, 4096);
	for (int32 S = 0; S <= Steps; S++) Points.Add(Spline.GetLocationAtDistanceAlongSpline(FMath::Lerp(From, To, double(S) / Steps), ESplineCoordinateSpace::World));
	return Points;
}
}
