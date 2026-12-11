// ACSRoadNetworkActor's side of the plots' handles (CityLotEdit, 2026-11-27; CSCityLotHandles.h): a batch plot dragged becomes a manual
// building of the field (CSCityManualLot.h) with the look this network gave it.
#include "CSRoadNetworkActor.h"

#include "CSCityFacadeKit.h"
#include "CSCityLayout.h"
#include "CSCityLotsGpu.h"
#include "CSCityManualLot.h"
#include "CSCityStreetActor.h"
#include "EngineUtils.h"

void ACSRoadNetworkActor::ManualLotsChanged(const FBox2D& Box)
{
	if (!Box.bIsValid) return;
	bool bStreets = false;
	for (ACSCityStreetActor* Street : TActorRange<ACSCityStreetActor>(GetWorld())) bStreets |= NetworkOf(Street) == this;
	if (!bBatchBuildings && !bStreets) return;
	if (bBatchBuildings) ManualBoxes.Add(Box);
	// The ground tiles the box reaches look again at what bears on them (their reserved blocks: ManualReservations), as a field's box does.
	if (bBatchBuildings && bBuildGround)
	{
		GroundFieldBoxes.Add(Box);
		if (GroundFieldBoxes.Num() > 64)
		{
			FBox2D All(ForceInit);
			for (const FBox2D& One : GroundFieldBoxes) All += One;
			GroundFieldBoxes = { All };
		}
	}
	RequestRebuild();
}

bool ACSRoadNetworkActor::ManualLotOf(uint64 LotId, FCSCityManualLot& Out) const
{
	if (!LotState || LotId == 0) return false;
	// The tiles as written: the plots with a building on them (the interaction data, CSCityLotsGpu.h).
	const CSCity::FLot* Found = nullptr;
	for (const TPair<FIntPoint, TArray<CSCity::FLot>>& Pair : LotState->TileLots)
	{
		for (const CSCity::FLot& Lot : Pair.Value)
		{
			if (Lot.Id != LotId) continue;
			Found = &Lot;
			break;
		}
		if (Found) break;
	}
	if (!Found || Found->Corners.Num() < 3) return false;
	const CSCity::FLot& Lot = *Found;
	Out = FCSCityManualLot();
	Out.Origin = ECSCityManualLotOrigin::Moved;
	// As LotBuilding draws a batch building's (CSCityFacade.cpp): it looks as it did.
	Out.Seed = uint32(Lot.Id ^ (Lot.Id >> 32));
	Out.Corners = Lot.Corners;
	// CityEditGpu wave 12 D6a-3 (CSCityLotsGpu.h, Projected): projected, a plot's corners are the shape its edges were cut or pushed to and its
	// building the rectangle inscribed in it (Centre, Front, Width, Depth): the building placed by hand keeps that rectangle, counter-clockwise
	// as CSCityFieldManual's footprint is, not the shape round it.
	if (LotState->bProjected && Lot.Width > 0.0 && Lot.Depth > 0.0 && !Lot.Front.IsNearlyZero())
	{
		const FVector2D Front = Lot.Front.GetSafeNormal();
		const FVector2D W = FVector2D(Front.Y, -Front.X) * (Lot.Width * 0.5);
		const FVector2D D = Front * (Lot.Depth * 0.5);
		Out.Corners = { Lot.Centre - W - D, Lot.Centre + W - D, Lot.Centre + W + D, Lot.Centre - W + D };
	}
	Out.Base = Lot.Base;
	Out.Height = Lot.Height;
	Out.Centre = Lot.Centre;
	Out.Front = Lot.Front;
	Out.Width = Lot.Width;
	Out.Depth = Lot.Depth;
	Out.Drop = Lot.Drop;
	Out.DropX = Lot.DropX;
	Out.DropY = Lot.DropY;
	Out.FrontRoom = Lot.FrontRoom;
	Out.Kit = ResolveBuildingKit();
	for (const UCSCityFacadeKit* Style : ResolveStyleKits()) Out.StyleKits.Add(const_cast<UCSCityFacadeKit*>(Style));
	return true;
}
