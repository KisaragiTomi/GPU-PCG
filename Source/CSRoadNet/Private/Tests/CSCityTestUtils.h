// What the city tests share: a plain box's facade kit and a corner piece on it, a Night City prop's profile and kit copied for a test to
// set, plots in a fixed order and their ids, and the opening of a test that builds a network or a street. The tests written before these
// keep their own openings, each setting what it needs its own way; new tests start from these.
#pragma once

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityAttachmentProfile.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "CSCityLayout.h"
#include "CSCityStreetActor.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/Package.h"

namespace CSCityTestUtils
{
// A plain box's kit: the slots from the wall to the ground storey's windows (round corners, overhangs and the rest have tests of their
// own), 3 m bays, 4 m storeys, walls 50 cm deep, a parapet, a flat roof, 1 m inner corners and 40 cm outer ones, which take no bays. No
// ground storey of its own, no pipes or attachments (their passes look through every building of a write): a test adds what it needs.
inline CSCity::FFacadeKitShape BoxKit()
{
	using CSCity::EFacadeSlot;
	CSCity::FFacadeKitShape Kit;
	for (int32 Slot = 0; Slot <= int32(EFacadeSlot::GroundWindow); Slot++) Kit.bHas[Slot] = true;
	Kit.Bay = 300.0;
	Kit.Storey = 400.0;
	Kit.Parapet = 110.0;
	for (const EFacadeSlot Slot : { EFacadeSlot::Wall, EFacadeSlot::Window, EFacadeSlot::Door, EFacadeSlot::GroundWall, EFacadeSlot::GroundWindow }) Kit.Bounds[int32(Slot)] = FBox(FVector(0.0, -50.0, 0.0), FVector(300.0, 0.0, 400.0));
	Kit.Bounds[int32(EFacadeSlot::Parapet)] = FBox(FVector(0.0, -40.0, 0.0), FVector(300.0, 0.0, 110.0));
	Kit.Bounds[int32(EFacadeSlot::Roof)] = FBox(FVector(0.0, 0.0, -20.0), FVector(300.0, 300.0, 0.0));
	Kit.Bounds[int32(EFacadeSlot::CornerInner)] = FBox(FVector(0.0, 0.0, 0.0), FVector(100.0, 100.0, 400.0));
	// A corner 40 cm along the sides and into the building: the passes take it from the piece's box.
	Kit.Bounds[int32(EFacadeSlot::Corner)] = FBox(FVector(0.0, -40.0, 0.0), FVector(40.0, 0.0, 400.0));
	return Kit;
}

// A corner piece Size wide along both walls and into the building, a storey tall (a round one's box): the kit's own (Auto) or a corner
// style's.
inline void SetCorner(CSCity::FFacadeKitShape& Kit, double Size, ECSCityCornerStyle Style = ECSCityCornerStyle::Auto)
{
	const int32 Slot = CSCity::FacadeCornerSlot(Style, CSCity::EFacadeCornerPiece::Corner);
	Kit.bHas[Slot] = true;
	Kit.Bounds[Slot] = FBox(FVector(0.0, -Size, 0.0), FVector(Size, 0.0, 400.0));
}

// A Night City prop's profile (Scripts/NightCity/MakeNCSimpleAttachmentAssets.py) copied, its placement set here: the category it takes,
// the height it is most at home at and how far round it, the lowest it goes (no highest), a 10 cm clearance and the piece it hangs from.
// Null when the asset is not there.
inline UCSCityAttachmentProfile* NCPiece(const TCHAR* Name, FName Category, float Preferred, float Spread, float Lowest, UCSCityAttachmentProfile* Support = nullptr)
{
	const FString Path = FString::Printf(TEXT("/PCGPlugins/CSRoadNet/Props/Attachment/DA_Attachment_NCProp_%s.DA_Attachment_NCProp_%s"), Name, Name);
	UCSCityAttachmentProfile* Source = LoadObject<UCSCityAttachmentProfile>(nullptr, *Path);
	if (!Source) return nullptr;
	UCSCityAttachmentProfile* Piece = DuplicateObject<UCSCityAttachmentProfile>(Source, GetTransientPackage());
	Piece->Placement.Category = Category;
	Piece->Placement.PreferredHeight = Preferred;
	Piece->Placement.HeightSpread = Spread;
	Piece->Placement.MinHeight = Lowest;
	Piece->Placement.MaxHeight = 0.0f;
	Piece->Placement.Clearance = 10.0f;
	Piece->Placement.Support = Support;
	return Piece;
}

// A Night City kit (Scripts/NightCity/MakeNCSimpleModules.py) copied, carrying the attachments given (each a piece and its weight) at
// Density in place of its own. Null when the asset is not there.
inline UCSCityFacadeKit* NCKitWithAttachments(const TCHAR* Name, float Density, const TArray<TPair<UCSCityAttachmentProfile*, float>>& Attachments)
{
	const FString Path = FString::Printf(TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/%s.%s"), Name, Name);
	UCSCityFacadeKit* Source = LoadObject<UCSCityFacadeKit>(nullptr, *Path);
	if (!Source) return nullptr;
	UCSCityFacadeKit* Kit = DuplicateObject<UCSCityFacadeKit>(Source, GetTransientPackage());
	Kit->Attachments.Reset();
	for (const TPair<UCSCityAttachmentProfile*, float>& Entry : Attachments)
	{
		FCSCityFacadeAttachment& Attachment = Kit->Attachments.AddDefaulted_GetRef();
		Attachment.Piece = Entry.Key;
		Attachment.Weight = Entry.Value;
	}
	Kit->AttachmentDensity = Density;
	return Kit;
}

// Plots in a fixed order, whatever order they were read in (a base's is its rows'): by id, then by middle, so that two plots of one id
// come out in the same order either way.
inline TArray<CSCity::FLot> Sorted(TArray<CSCity::FLot> Lots)
{
	Lots.Sort([](const CSCity::FLot& A, const CSCity::FLot& B)
	{
		if (A.Id != B.Id) return A.Id < B.Id;
		if (A.Centre.X != B.Centre.X) return A.Centre.X < B.Centre.X;
		return A.Centre.Y < B.Centre.Y;
	});
	return Lots;
}

inline TSet<uint64> Ids(const TArray<CSCity::FLot>& Lots)
{
	TSet<uint64> Out;
	for (const CSCity::FLot& Lot : Lots) Out.Add(Lot.Id);
	return Out;
}

// Whether the CS2 data the networks build from is there (CSRoadTest::Library). Without it Test is warned that it is skipped, and the test
// is to return true then (skipped, not failed): if (!CSCityTestUtils::RequireLibrary(*this)) return true;
inline bool RequireLibrary(FAutomationTestBase& Test)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (Lib.bLoaded) return true;
	Test.AddWarning(Lib.Error + TEXT(" (skipped)"));
	return false;
}

// A new editor map and a road network in it, set up as a small, quick test wants one: updated locally, no Nanite baked, every tile written
// in the rebuild that changed it, never held back for video memory. Batch buildings, tile sizes and the ground are the test's to set. Null,
// the test failed, without the map or the network.
inline ACSRoadNetworkActor* NewNetwork(FAutomationTestBase& Test, UWorld*& OutWorld)
{
	OutWorld = FAutomationEditorCommonUtils::CreateNewMap();
	if (!Test.TestNotNull(TEXT("editor world"), OutWorld)) return nullptr;
	ACSRoadNetworkActor* Network = OutWorld->SpawnActor<ACSRoadNetworkActor>();
	if (!Test.TestNotNull(TEXT("network actor"), Network)) return nullptr;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->MaxTilesPerBatch = 0;
	Network->MinFreeVideoMemory = 0;
	return Network;
}

// A street of buildings (ACSCityStreetActor) along the straight line From to To (world, cm), its buildings at the street's height (a test
// map has no ground to trace). The test sets the rest, then rebuilds it. Null, the test failed, without one.
inline ACSCityStreetActor* SpawnStreet(FAutomationTestBase& Test, UWorld* World, const FVector& From, const FVector& To)
{
	ACSCityStreetActor* Street = World->SpawnActor<ACSCityStreetActor>();
	if (!Test.TestNotNull(TEXT("street"), Street)) return nullptr;
	Street->bOnGround = false;
	Street->Street->SetSplinePoints({ From, To }, ESplineCoordinateSpace::World);
	return Street;
}
}

#endif
