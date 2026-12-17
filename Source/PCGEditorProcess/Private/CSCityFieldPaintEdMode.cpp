#include "CSCityFieldPaintEdMode.h"

#include "CSCityFieldActor.h"
#include "Editor.h"
#include "Engine/HitResult.h"
#include "InputCoreTypes.h"
#include "UnrealClient.h"

const FEditorModeID FCSCityFieldPaintEdMode::EM_CSCityFieldPaint = TEXT("CSCityFieldPaintEdMode");

void FCSCityFieldPaintEdMode::SetTargetActor(ACSCityFieldActor* InTargetActor)
{
	EndStroke();
	TargetActor = InTargetActor;
	ResetBrushState();
}

AActor* FCSCityFieldPaintEdMode::GetBrushTargetActor() const
{
	return TargetActor.Get();
}

FCSBrushSettings FCSCityFieldPaintEdMode::GetBrushSettings() const
{
	FCSBrushSettings Settings;
	const ACSCityFieldActor* Target = TargetActor.Get();
	if (!Target) return Settings;
	Settings.Radius = Target->BrushRadius * 100.0f;
	Settings.TraceRadius = 0.0f;
	// Cells are written over, not placed: spacing means nothing here.
	Settings.MinSpacing = 0.0f;
	// A dab of the whole brush at the cursor.
	Settings.SamplesPerMouseMove = 1;
	return Settings;
}

void FCSCityFieldPaintEdMode::SamplePendingPoints()
{
	ACSCityFieldActor* Target = TargetActor.Get();
	if (!Target || !IsBrushTraceValid()) return;
	if (!bInTransaction && GEditor)
	{
		GEditor->BeginTransaction(NSLOCTEXT("CSCityFieldPaint", "Stroke", "Paint City Field"));
		Target->Modify();
		bInTransaction = true;
		// A terrace stroke takes its top from the ground where it starts, and keeps it however far it goes.
		if (Target->BrushChannel == ECSCityFieldChannel::Terrace) Target->BeginTerraceStroke(GetBrushLocation());
	}
	// No-build is a value below 0 (CSCityFieldBuildingMaps.h: the density map's; CSCityFieldBuildingBitmap.h: the building bitmap's), which the
	// brush's own (0 up in its details) never is: the dab takes it for itself, the brush's value as it was after (never in the stroke's undo).
	int32* Value = nullptr;
	if (bNoBuildStroke && Target->BrushChannel == ECSCityFieldChannel::BuildingDensity) Value = &Target->BrushBuildingDensity;
	if (bNoBuildStroke && Target->BrushChannel == ECSCityFieldChannel::BuildingBitmap) Value = &Target->BrushBuildingBitmap;
	if (!Value)
	{
		Target->PaintDab(FVector2D(GetBrushLocation()));
		return;
	}
	const int32 Was = *Value;
	*Value = -1;
	Target->PaintDab(FVector2D(GetBrushLocation()));
	*Value = Was;
}

bool FCSCityFieldPaintEdMode::InputKey(FEditorViewportClient* ViewportClient, FViewport* Viewport, FKey Key, EInputEvent Event)
{
	// Whether a stroke paints no-build is decided as it starts (Shift held), and kept to its end.
	if (Key == EKeys::LeftMouseButton && Event == IE_Pressed && Viewport) bNoBuildStroke = Viewport->KeyState(EKeys::LeftShift) || Viewport->KeyState(EKeys::RightShift);
	return FCSBrushEdModeBase::InputKey(ViewportClient, Viewport, Key, Event);
}

void FCSCityFieldPaintEdMode::EndStroke()
{
	if (ACSCityFieldActor* Target = TargetActor.Get()) Target->EndPaintStroke();
	if (bInTransaction && GEditor) GEditor->EndTransaction();
	bInTransaction = false;
}

void FCSCityFieldPaintEdMode::CommitSamples(const TArray<FCSBrushSample>& /*Samples*/)
{
	EndStroke();
}

void FCSCityFieldPaintEdMode::ClearBrushTarget()
{
	// Esc or leaving the mode does not come through the commit: what was painted is painted.
	EndStroke();
	TargetActor.Reset();
}

bool FCSCityFieldPaintEdMode::TraceCandidatePoint(const FVector& Start, const FVector& End, FHitResult& OutHit) const
{
	if (FCSBrushEdModeBase::TraceCandidatePoint(Start, End, OutHit)) return true;
	const ACSCityFieldActor* Target = TargetActor.Get();
	if (!Target) return false;
	// No collision under the cursor: the plane the map is drawn on.
	const double Z = Target->GetActorLocation().Z;
	const double Run = End.Z - Start.Z;
	if (FMath::IsNearlyZero(Run)) return false;
	const double T = (Z - Start.Z) / Run;
	if (T < 0.0 || T > 1.0) return false;
	const FVector Hit = FMath::Lerp(Start, End, T);
	OutHit = FHitResult();
	OutHit.bBlockingHit = true;
	OutHit.ImpactPoint = Hit;
	OutHit.Location = Hit;
	OutHit.ImpactNormal = FVector::UpVector;
	OutHit.Normal = FVector::UpVector;
	return true;
}
