// ACSCityFieldActor's manual buildings (CityLotEdit, 2026-11-27): CSCityFieldActor.h has the rules, CSCityManualLots.h the table on the GPU,
// CSCityManualFacades.h their facades.
#include "CSCityFieldActor.h"

#include "CSCityBuildingPrint.h"
#include "CSCityGpuDirty.h"
#include "CSCityGround.h"
#include "CSCityLayout.h"
#include "CSCityManualFacades.h"
#include "CSCityManualLots.h"
#include "CSCityStreetActor.h"
#include "CSGpuInstancedMeshComponent.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"

namespace
{
// The ground its building stands on: the Width by Depth rectangle on its front, counter-clockwise (the site rule's, as a batch plot's); with no
// size, its plot.
TArray<FVector2D> CSCityFieldManual_Footprint(const FCSCityManualLot& Lot)
{
	if (Lot.Width <= 0.0 || Lot.Depth <= 0.0 || Lot.Front.IsNearlyZero()) return Lot.Corners;
	const FVector2D Front = Lot.Front.GetSafeNormal();
	const FVector2D Along(Front.Y, -Front.X);
	const FVector2D W = Along * (Lot.Width * 0.5);
	const FVector2D D = Front * (Lot.Depth * 0.5);
	return { Lot.Centre - W - D, Lot.Centre + W - D, Lot.Centre + W + D, Lot.Centre - W + D };
}

// A manual building's id from its key (CSCity::ManualFacadeKey's halves).
int64 CSCityFieldManual_IdOf(const FIntPoint& Key)
{
	return int64(uint64(uint32(Key.X)) | (uint64(uint32(Key.Y)) << 32));
}

// A plot of more corners than the table holds: the smallest box round it (as a reserved plot's, CSCityLotsGpu.cpp's PackPolygonRows).
TArray<FVector2D> CSCityFieldManual_Corners(const TArray<FVector2D>& Corners)
{
	if (Corners.Num() <= CSCity::ManualLotMaxCorners) return Corners;
	const CSCity::FBlock Block = CSCity::HullBlock(Corners, 0.0, 1.0);
	const FVector2D Front = Block.Front.GetSafeNormal();
	const FVector2D Along(Front.Y, -Front.X);
	const FVector2D Middle(Block.Base);
	const FVector2D W = Along * (Block.Width * 0.5);
	const FVector2D D = Front * (Block.Depth * 0.5);
	return { Middle - W - D, Middle + W - D, Middle + W + D, Middle - W + D };
}
}

void ACSCityFieldActor::EnsureManual()
{
	if (IsTemplate() || !GetWorld()) return;
	if (!ManualGpu)
	{
		ManualGpu = MakeShared<CSCity::FManualLotsGpu>();
		ManualGpu->ReplaceAll(ManualLots);
	}
	if (ManualFacades) return;
	ManualFacades = MakeShared<CSCity::FManualFacades>(*this);
	ManualFacades->FindLot = [this](int64 Id) { return FindManualLot(Id); };
	ManualFacades->OnComponents = [this](TArray<UCSGpuInstancedMeshComponent*>&& Components)
	{
		ManualFacade.Reset(Components.Num());
		for (UCSGpuInstancedMeshComponent* Component : Components) ManualFacade.Add(Component);
	};
	// Each written once its scan says where it stands.
	TArray<int64> Ids;
	for (const FCSCityManualLot& Lot : ManualLots) Ids.Add(Lot.Id);
	ScanManualLots(Ids, /*bEdit*/ true);
}

void ACSCityFieldActor::ManualLotsReloaded()
{
	if (IsTemplate() || !GetWorld()) return;
	NumManualLots = ManualLots.Num();
	if (!ManualGpu || !ManualFacades)
	{
		EnsureManual();
		return;
	}
	// The GPU's table made again from the CPU's copy; what was on its way back is what that copy now says otherwise.
	ManualGpu->LandReadbacks(/*bWait*/ false);
	ManualGpu->ReplaceAll(ManualLots);
	ManualEditBoxes.Reset();
	ManualEditSteps.Reset();
	ManualLookBoxes.Reset();
	// Those the copy no longer has gone; the rest written again once their scans say where they stand (an edit's scan each).
	TSet<int64> Keep;
	TArray<int64> Ids;
	for (const FCSCityManualLot& Lot : ManualLots)
	{
		Keep.Add(Lot.Id);
		Ids.Add(Lot.Id);
	}
	ManualFacades->Prune(Keep);
	for (auto It = ManualSites.CreateIterator(); It; ++It) if (!Keep.Contains(It.Key())) It.RemoveCurrent();
	for (auto It = ManualScanEdits.CreateIterator(); It; ++It) if (!Keep.Contains(It.Key())) It.RemoveCurrent();
	for (auto It = ManualCooling.CreateIterator(); It; ++It) if (!Keep.Contains(*It)) It.RemoveCurrent();
	ScanManualLots(Ids, /*bEdit*/ true);
}

void ACSCityFieldActor::ScanManualLots(const TArray<int64>& Ids, bool bEdit)
{
	UWorld* InWorld = GetWorld();
	if (IsTemplate() || !InWorld || Ids.Num() == 0) return;
	if (!ManualPrint) ManualPrint = CSCity::MakeBuildingPrintTable();
	TArray<FIntPoint> Keys;
	TArray<TArray<FVector2D>> Hulls;
	// A building placed by hand widened to its kit's least size keeps the paths off its outline as drawn (FCSCityManualLot::Drawn).
	TArray<TArray<FVector2D>> Drawn;
	TArray<uint32> Edits;
	for (const int64 Id : Ids)
	{
		const int32 Index = ManualIndexOf(Id);
		if (Index == INDEX_NONE) continue;
		uint32& Count = ManualScanEdits.FindOrAdd(Id);
		if (bEdit) Count++;
		Keys.Add(CSCity::ManualFacadeKey(Id));
		Hulls.Add(CSCityFieldManual_Footprint(ManualLots[Index]));
		TArray<FVector2D>& Outline = Drawn.AddDefaulted_GetRef();
		for (const FVector2D& Corner : ManualLots[Index].Drawn) Outline.Add(ManualLots[Index].Centre + Corner);
		Edits.Add(Count);
	}
	if (Keys.Num() == 0) return;
	CSCity::StartBuildingPrintScans(*ManualPrint, InWorld, Keys, Hulls,
		[Weak = TWeakObjectPtr<ACSCityFieldActor>(this), Edits, bEdit](TConstArrayView<FIntPoint> Landed, TArray<CSCity::FBuildingPrintResult>&& Results)
	{
		if (ACSCityFieldActor* This = Weak.Get()) This->ManualScanned(Landed, Results, Edits, bEdit);
	}, Drawn);
	StartFieldTicker();
}

void ACSCityFieldActor::ManualScanned(TConstArrayView<FIntPoint> Keys, const TArray<CSCity::FBuildingPrintResult>& Results, const TArray<uint32>& Edits, bool bEdit)
{
	if (!ManualFacades) return;
	for (int32 K = 0; K < Keys.Num() && K < Results.Num(); K++)
	{
		const int64 Id = CSCityFieldManual_IdOf(Keys[K]);
		const int32 Index = ManualIndexOf(Id);
		if (Index == INDEX_NONE) continue;
		// An edit's scan another edit has since followed: that one's writes.
		if (Edits.IsValidIndex(K) && ManualScanEdits.FindRef(Id) != Edits[K]) continue;
		const CSCity::FBuildingPrintResult& Result = Results[K];
		if (Result.bSite) ManualSites.Add(Id, uint8(Result.Site));
		const bool bBuilt = CSCity::ELotSite(ManualSites.FindRef(Id)) != CSCity::ELotSite::None;
		const bool bCool = ManualCooling.Remove(Id) > 0;
		const FCSCityManualLot& Lot = ManualLots[Index];
		// Over a path or across a terrace's side: not built there (as a building placed by hand is not); its plot still cuts the batch plots.
		if (!bBuilt)
		{
			ManualFacades->Remove(Id);
			continue;
		}
		if (!bEdit && !Result.bChanged && !bCool) continue;
		if (bCool) ManualFacades->Cool(Lot);
		else ManualFacades->Write(Lot);
	}
	StartFieldTicker();
}

void ACSCityFieldActor::ManualGroundChanged(const FBox2D& Box)
{
	if (!Box.bIsValid || ManualLots.Num() == 0) return;
	// Where a building's write reads the field (its corners read the cells round them) and where it stands.
	TArray<int64> Ids;
	for (const FCSCityManualLot& Lot : ManualLots)
	{
		if (ManualFacades && ManualFacades->IsHot(Lot.Id)) continue;
		FBox2D Over(ForceInit);
		for (const FVector2D& Corner : CSCityFieldManual_Footprint(Lot)) Over += Corner;
		if (Over.bIsValid && Over.ExpandBy(CellCm).Intersect(Box)) Ids.Add(Lot.Id);
	}
	ScanManualLots(Ids, /*bEdit*/ false);
}

bool ACSCityFieldActor::IsManualLotBuilt(int64 Id) const
{
	const uint8* Site = ManualSites.Find(Id);
	return !Site || CSCity::ELotSite(*Site) != CSCity::ELotSite::None;
}

bool ACSCityFieldActor::IsManualLotHot(int64 Id) const
{
	return ManualFacades && ManualFacades->IsHot(Id);
}

int32 ACSCityFieldActor::ManualIndexOf(int64 Id) const
{
	return ManualLots.IndexOfByPredicate([Id](const FCSCityManualLot& Lot) { return Lot.Id == Id; });
}

const FCSCityManualLot* ACSCityFieldActor::FindManualLot(int64 Id) const
{
	if (ManualGpu && ManualGpu->IsReadbackPending()) ManualGpu->LandReadbacks(/*bWait*/ true);
	const int32 Index = ManualIndexOf(Id);
	return Index != INDEX_NONE ? &ManualLots[Index] : nullptr;
}

const TArray<FCSCityManualLot>& ACSCityFieldActor::GetManualLots() const
{
	if (ManualGpu && ManualGpu->IsReadbackPending()) ManualGpu->LandReadbacks(/*bWait*/ true);
	return ManualLots;
}

const FCSCityManualLot* ACSCityFieldActor::PeekManualLot(int64 Id) const
{
	const int32 Index = ManualIndexOf(Id);
	return Index != INDEX_NONE ? &ManualLots[Index] : nullptr;
}

void ACSCityFieldActor::ManualReservations(TArray<TArray<FVector2D>>& Out, const FBox2D* Within) const
{
	for (const FCSCityManualLot& Lot : GetManualLots())
	{
		if (Lot.Corners.Num() < 3) continue;
		if (Within && !Lot.ReservedBox().Intersect(*Within)) continue;
		Out.Add(CSCity::Grow(Lot.Corners, Lot.Setback));
	}
}

int64 ACSCityFieldActor::AddManualLot(FCSCityManualLot Lot, USceneComponent* HotParent)
{
	if (IsTemplate() || !GetWorld() || Lot.Corners.Num() < 3) return 0;
	EnsureManual();
	Modify();
	Lot.Id = NextManualLotId++;
	Lot.Corners = CSCityFieldManual_Corners(Lot.Corners);
	ManualLots.Add(Lot);
	NumManualLots = ManualLots.Num();
	ManualEditSerial++;
	ManualGpu->Put(Lot);
	// Hot: drawn following its handle at once (never scanned while handled); else written once its scan says where it stands.
	if (HotParent) ManualFacades->Heat(Lot, HotParent);
	else ScanManualLots({ Lot.Id }, /*bEdit*/ true);
	ManualLotsChanged(Lot.ReservedBox());
	StartFieldTicker();
	return Lot.Id;
}

bool ACSCityFieldActor::MoveManualLot(int64 Id, const FVector& Delta)
{
	const int32 Index = ManualIndexOf(Id);
	if (Index == INDEX_NONE || !ManualGpu || Delta.IsNearlyZero()) return false;
	// The first step of an edit: the field goes into the transaction as it was (Modify lands what was on its way first).
	if (!ManualEditBoxes.Contains(Id))
	{
		Modify();
		ManualEditBoxes.Add(Id, ManualLots[Index].ReservedBox());
	}
	ManualEditSteps.FindOrAdd(Id) += Delta;
	ManualGpu->Move(Id, Delta);
	return true;
}

void ACSCityFieldActor::EndManualEdit()
{
	if (ManualEditBoxes.Num() == 0 || !ManualGpu) return;
	ManualEditSerial++;
	// The boxes they left and came to, from the steps handed out (the CPU's copy of where they are comes back after).
	FBox2D Told(ForceInit);
	for (const TPair<int64, FBox2D>& Pair : ManualEditBoxes)
	{
		if (!Pair.Value.bIsValid) continue;
		const FVector* Step = ManualEditSteps.Find(Pair.Key);
		Told += Pair.Value;
		Told += Pair.Value.ShiftBy(Step ? FVector2D(*Step) : FVector2D::ZeroVector);
	}
	ManualEditBoxes.Reset();
	ManualEditSteps.Reset();
	ManualGpu->ReadBack([Weak = TWeakObjectPtr<ACSCityFieldActor>(this), Told](CSCity::FManualLotsRead&& Read)
	{
		ACSCityFieldActor* This = Weak.Get();
		if (!This) return;
		This->ManualReadLanded(Read);
		if (Told.bIsValid) This->ManualLotsChanged(Told);
	});
	StartFieldTicker();
}

void ACSCityFieldActor::ManualReadLanded(const CSCity::FManualLotsRead& Read)
{
	if (!Read.bRead)
	{
		UE_LOG(LogCSRoadNet, Warning, TEXT("%s: the manual buildings moved did not come back from the GPU (%d slots): the CPU's copy keeps where they were"), *GetName(), Read.Slots.Num());
		return;
	}
	TArray<int64> Scan;
	for (int32 K = 0; K < Read.Slots.Num(); K++)
	{
		const FUintVector4* Rows = &Read.Rows[K * CSCity::ManualLotStride];
		const int32 Index = ManualIndexOf(CSCity::ManualLotIdOf(Rows));
		// Taken out since (the slot was emptied, or given to another).
		if (Index == INDEX_NONE || ManualGpu->SlotOf(ManualLots[Index].Id) != Read.Slots[K]) continue;
		FCSCityManualLot& Lot = ManualLots[Index];
		CSCity::UnpackManualLot(Rows, Lot);
		// Still handled: its own page draws it where the handle is; it is scanned when it goes back cold.
		const bool bCool = ManualCoolAfterRead.Remove(Lot.Id) > 0;
		if (ManualFacades && ManualFacades->IsHot(Lot.Id) && !bCool) continue;
		if (bCool) ManualCooling.Add(Lot.Id);
		Scan.Add(Lot.Id);
	}
	// Where they went: written there once their scan says they can stand there (or let go there).
	ScanManualLots(Scan, /*bEdit*/ true);
}

bool ACSCityFieldActor::RemoveManualLot(int64 Id)
{
	const int32 Index = ManualIndexOf(Id);
	if (Index == INDEX_NONE) return false;
	Modify();
	const FBox2D Box = ManualLots[Index].ReservedBox();
	ManualLots.RemoveAt(Index);
	NumManualLots = ManualLots.Num();
	ManualEditSerial++;
	ManualEditBoxes.Remove(Id);
	ManualEditSteps.Remove(Id);
	FBox2D Looked;
	const bool bLooked = ManualLookBoxes.RemoveAndCopyValue(Id, Looked) && Looked.bIsValid;
	ManualCoolAfterRead.Remove(Id);
	ManualCooling.Remove(Id);
	ManualSites.Remove(Id);
	ManualScanEdits.Remove(Id);
	if (ManualPrint) ManualPrint->Release(CSCity::ManualFacadeKey(Id));
	if (ManualGpu) ManualGpu->Remove(Id);
	if (ManualFacades) ManualFacades->Remove(Id);
	// And what a setback being changed covered and had not told yet.
	ManualLotsChanged(bLooked ? Box + Looked : Box);
	return true;
}

bool ACSCityFieldActor::SetManualLook(int64 Id, const FCSCityManualLotLook& Look, bool bFinished)
{
	// One a drag is moving: the CPU's copy is not where the GPU has it until the drag's end has come back.
	if (ManualIndexOf(Id) == INDEX_NONE || !ManualGpu || ManualEditBoxes.Contains(Id)) return false;
	// Into the transaction as it was (Modify lands what was on its way the first time), and caught up besides (outside a transaction Modify
	// lands nothing): the slot put back below is where the GPU has it.
	Modify();
	if (ManualGpu->IsReadbackPending()) ManualGpu->LandReadbacks(/*bWait*/ true);
	const int32 Index = ManualIndexOf(Id);
	if (Index == INDEX_NONE) return false;
	FCSCityManualLot& Lot = ManualLots[Index];
	const FCSCityManualLotLook Was = FCSCityManualLotLook::Of(Lot);
	const FBox2D WasBox = Lot.ReservedBox();
	if (!(Was == Look))
	{
		Look.ApplyTo(Lot);
		ManualEditSerial++;
		// What the GPU keeps of it (CSCityManualLots.h): its box's height and its plot's setback among the rest; the kits and the massing are the
		// CPU's own.
		if (Lot.Height != Was.Height || Lot.Setback != Was.Setback) ManualGpu->Put(Lot);
		// Handled: its own page, at once (never scanned while it follows its handle); else once its scan says where it stands.
		if (ManualFacades && ManualFacades->IsHot(Id)) ManualFacades->Write(Lot);
		else ScanManualLots({ Id }, /*bEdit*/ true);
		// Its setback reaches the batch plots, the ground and the streets round it.
		if (Lot.Setback != Was.Setback)
		{
			FBox2D& Covered = ManualLookBoxes.FindOrAdd(Id, FBox2D(ForceInit));
			Covered += WasBox;
			Covered += Lot.ReservedBox();
		}
	}
	FBox2D Told;
	if (bFinished && ManualLookBoxes.RemoveAndCopyValue(Id, Told) && Told.bIsValid) ManualLotsChanged(Told);
	StartFieldTicker();
	return true;
}

void ACSCityFieldActor::HeatManualLot(int64 Id, USceneComponent* Parent)
{
	EnsureManual();
	const int32 Index = ManualIndexOf(Id);
	if (Index == INDEX_NONE || !ManualFacades) return;
	ManualCoolAfterRead.Remove(Id);
	// Hot again before its cooling scan was back (a handle placed again, ACSCityLotEditActor::Apply): that scan writes its hot page, not cools it,
	// else it would go cold under a handle still holding it.
	ManualCooling.Remove(Id);
	ManualFacades->Heat(ManualLots[Index], Parent);
	StartFieldTicker();
}

void ACSCityFieldActor::CoolManualLot(int64 Id)
{
	const int32 Index = ManualIndexOf(Id);
	if (Index == INDEX_NONE || !ManualFacades || !ManualFacades->IsHot(Id)) return;
	// Where it went comes back with its readback: it goes back cold then.
	if (ManualGpu && (ManualGpu->IsReadbackPending() || ManualEditBoxes.Contains(Id)))
	{
		ManualCoolAfterRead.Add(Id);
		return;
	}
	// Back cold once its scan says where it stands (written there, or let go there).
	ManualCooling.Add(Id);
	ScanManualLots({ Id }, /*bEdit*/ true);
}

void ACSCityFieldActor::ManualKitsReady()
{
	if (ManualFacades) ManualFacades->KitsReady();
}

void ACSCityFieldActor::ManualLotsChanged(const FBox2D& Box)
{
	if (!Box.bIsValid || !GetWorld()) return;
	// The road networks derive their plots there again (reading the table on the GPU), their ground and streets with them; the streets of no
	// network lay themselves out again where it reaches them. Nothing of the field's own cells changed: the buildings placed by hand need not look.
	for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(GetWorld())) Network->ManualLotsChanged(Box);
	for (ACSCityStreetActor* Street : TActorRange<ACSCityStreetActor>(GetWorld())) if (!ACSRoadNetworkActor::NetworkOf(Street)) Street->FieldChanged(Box);
}

ACSCityFieldActor* ACSCityFieldActor::FindOrMake(UWorld* World)
{
	if (!World) return nullptr;
	if (ACSCityFieldActor* Found = Find(World)) return Found;
	if (World->IsGameWorld()) return nullptr;
	FActorSpawnParameters Params;
	Params.ObjectFlags |= RF_Transactional;
	ACSCityFieldActor* Made = World->SpawnActor<ACSCityFieldActor>(FVector::ZeroVector, FRotator::ZeroRotator, Params);
	if (Made) UE_LOG(LogCSRoadNet, Log, TEXT("%s: no city field in the level; made one for its manual buildings"), *Made->GetName());
	return Made;
}
