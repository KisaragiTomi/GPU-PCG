// Air blocks: boxes over the street, an object of their own (user ruling 2026-11-12). A building stands on its plot and knows
// nothing of them; an air block hangs over the street in front of the building line with nothing under it and nothing holding
// it up, and if no building stands behind it, it floats (user 2026-11-23: for now nothing needs to stand behind or under it). Night
// City's upper storeys reach over the sidewalk and road this way at three in ten curb points, from the second storey
// (Scripts/NightCity/nc_overhang.py).
//
// The street's air is the road's. Each side's runs from a little behind the building line (Embed, so that the block's back is
// buried in whatever stands there) out towards the road's middle and stops half CentreGap short of it, so the two sides never
// meet: nothing has to be weighed against the other side, in this layout or across tiles and writes. Along the road a block every
// Frontage slot at most, Chance of the slots, none within a cross road's band (its half width and JunctionMargin; the junctions),
// none in front of the building line where a plot pokes into the air (a corner plot of a cross street), none over another block.
// The layout is the GPU's (CityEditGpu C2, CSCityAirLotsGpu.h has its rules): here are what a block is and what it is built as.
// What a block is made of is the facade kit's, as a building's (FFacadeBuilding::bAirborne): it votes for its style over its own
// walls like any building, so it may well be another kit than the building behind it.
#pragma once

#include "CoreMinimal.h"
#include "CSCityAirBlockSettings.h"
#include "CSCityFacade.h"
#include "CSCityLayout.h"

namespace CSCity
{
struct FAirLotSettings
{
	// A block every Frontage along the road at most (Gap of it kept between neighbours), Chance of the slots taken.
	double Frontage = 1500.0;
	double Gap = 300.0;
	double Chance = 0.4;
	// Kept clear at the road's middle, half of it each side.
	double CentreGap = 100.0;
	// How far its back reaches behind the building line.
	double Embed = 50.0;
	// How far from a cross road's half width a block keeps.
	double JunctionMargin = 100.0;
	// Its size in bays: along the road, out from the building line (no further than the side's air allows). None under the least bays
	// either way (CityEditGpu wave 12 W2: a side whose air does not reach that deep, or a slot too short for it, has none).
	double Bay = 300.0;
	int32 MinBays = 2;
	int32 MaxBays = 4;
	int32 MinDepthBays = 2;
	int32 MaxDepthBays = 3;
	// Storeys tall, and the kit's storey it starts at (1: the first above the ground storey).
	int32 MinStoreys = 1;
	int32 MaxStoreys = 3;
	int32 MinFirstStorey = 1;
	int32 MaxFirstStorey = 2;
	// The building line for roads that set no setback (FRoadLine::Setback), and the storey height its box's Height is counted in (the
	// kit rounds it to its own).
	double Setback = 300.0;
	double Storey = 400.0;
	int32 Seed = 1;
};

struct FAirLot
{
	// From its anchor line, side and slot only.
	uint64 Id = 0;
	// Its box: Base at the road's highest along it (the facade lifts it FirstStorey storeys of the kit), Front towards the road's middle,
	// Width along the road, Depth out from the building line.
	FBlock Block;
	int32 FirstStorey = 1;
	FPolygon Footprint;
};

// The settings in centimetres from the properties' metres; the roads' default setback and the storey height in cm. LeastSize (cm): the least
// size across and deep of a building of the kits the blocks are written with (FacadeLeastSize; 0: not known). No block under two bays and what
// its corners take either way (CityEditGpu wave 12 W2, the user's ruling of 2026-12-10): the least bays along and deep two and as many as
// LeastSize takes, a slot along the road long enough for them and the gap.
FAirLotSettings AirLotSettings(const FCSCityAirBlockSettings& In, double Setback, double Storey, double LeastSize = 0.0);
// An air lot's building for WriteFacade: a box with nothing on the ground, all one kit.
FFacadeBuilding AirBuilding(const FAirLot& Air);
}
