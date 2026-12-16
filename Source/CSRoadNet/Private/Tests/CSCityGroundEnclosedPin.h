// CityEditGpu_Plan.md item 9 (CSCityGroundEnclosure.h; on by default since the user's ruling of 2026-12-16): a test of how the road map, the
// field and the plots have the ground looked at and written, from before the enclosures, pins CSCity.GroundEnclosed to 0 for its scope (ground
// only where the height map is painted). On, an edit's enclosure update has the ground looked at once more when it lands (its flips widened by
// the band: ACSRoadNetworkActor::GroundEnclosureLanded), and a band road reaches the rows of tiles 50 m further; the City.GroundEnclosed* tests
// cover those.
#pragma once

#include "CSCityCVarPin.h"

class FCSCityGroundEnclosedPin : public FCSCityCVarPin
{
public:
	FCSCityGroundEnclosedPin() : FCSCityCVarPin(TEXT("CSCity.GroundEnclosed"), 0, TEXT("CityEditGpu_Plan.md item 9")) {}
};
