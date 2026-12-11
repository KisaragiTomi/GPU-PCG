#include "CSCityAirLots.h"

namespace CSCity
{
FAirLotSettings AirLotSettings(const FCSCityAirBlockSettings& In, double Setback, double Storey, double LeastSize)
{
	FAirLotSettings Out;
	Out.Frontage = FMath::Max(double(In.Frontage), 1.0) * 100.0;
	Out.Gap = FMath::Clamp(double(In.Gap), 0.0, double(In.Frontage) * 0.9) * 100.0;
	Out.Chance = FMath::Clamp(double(In.Chance), 0.0, 1.0);
	Out.CentreGap = FMath::Max(double(In.CentreGap), 0.0) * 100.0;
	Out.Embed = FMath::Max(double(In.Embed), 0.0) * 100.0;
	Out.JunctionMargin = FMath::Max(double(In.JunctionMargin), 0.0) * 100.0;
	Out.Bay = FMath::Max(double(In.BayWidth), 0.5) * 100.0;
	// Two bays at least and LeastSize either way (CityEditGpu wave 12 W2), the slot along the road no shorter than that and its gap.
	const int32 Least = FMath::Max(2, FMath::CeilToInt32(FMath::Max(LeastSize, 0.0) / Out.Bay - 1e-6));
	Out.MinBays = FMath::Max(In.MinBays, Least);
	Out.MaxBays = FMath::Max(In.MaxBays, Out.MinBays);
	Out.MinDepthBays = FMath::Max(In.MinDepthBays, Least);
	Out.MaxDepthBays = FMath::Max(In.MaxDepthBays, Out.MinDepthBays);
	Out.Frontage = FMath::Max(Out.Frontage, Out.Gap + double(Out.MinBays) * Out.Bay);
	Out.MinStoreys = FMath::Max(In.MinStoreys, 1);
	Out.MaxStoreys = FMath::Max(In.MaxStoreys, Out.MinStoreys);
	Out.MinFirstStorey = FMath::Clamp(In.MinFirstStorey, 1, 7);
	Out.MaxFirstStorey = FMath::Clamp(In.MaxFirstStorey, Out.MinFirstStorey, 7);
	Out.Setback = Setback;
	Out.Storey = FMath::Max(Storey, 100.0);
	Out.Seed = In.Seed;
	return Out;
}

FFacadeBuilding AirBuilding(const FAirLot& Air)
{
	FFacadeBuilding Building;
	Building.Block = Air.Block;
	Building.Seed = uint32(Air.Id ^ (Air.Id >> 32));
	Building.DoorAt = -1.0;
	Building.Shape = ECSCityMassShape::Box;
	Building.Stack = ECSCityMassStack::None;
	Building.bLockMassing = true;
	Building.bAirborne = true;
	Building.AirStorey = Air.FirstStorey;
	return Building;
}
}
