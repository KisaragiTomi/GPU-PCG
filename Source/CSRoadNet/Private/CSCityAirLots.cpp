#include "CSCityAirLots.h"

namespace CSCity
{
FAirLotSettings AirLotSettings(const FCSCityAirBlockSettings& In, double Setback, double Storey)
{
	FAirLotSettings Out;
	Out.Frontage = FMath::Max(double(In.Frontage), 1.0) * 100.0;
	Out.Gap = FMath::Clamp(double(In.Gap), 0.0, double(In.Frontage) * 0.9) * 100.0;
	Out.Chance = FMath::Clamp(double(In.Chance), 0.0, 1.0);
	Out.CentreGap = FMath::Max(double(In.CentreGap), 0.0) * 100.0;
	Out.Embed = FMath::Max(double(In.Embed), 0.0) * 100.0;
	Out.JunctionMargin = FMath::Max(double(In.JunctionMargin), 0.0) * 100.0;
	Out.Bay = FMath::Max(double(In.BayWidth), 0.5) * 100.0;
	Out.MinBays = FMath::Max(In.MinBays, 1);
	Out.MaxBays = FMath::Max(In.MaxBays, Out.MinBays);
	Out.MinDepthBays = FMath::Max(In.MinDepthBays, 1);
	Out.MaxDepthBays = FMath::Max(In.MaxDepthBays, Out.MinDepthBays);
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
