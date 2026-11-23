#include "CSCityPathActor.h"

#include "CSCityFieldActor.h"
#include "CSCityGroundResident.h"
#include "Engine/World.h"

UCSCityPathSplineComponent::UCSCityPathSplineComponent(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// 20 m straight ahead to start from.
	ClearSplinePoints(false);
	for (const FVector& Point : { FVector(0.0, 0.0, 0.0), FVector(2000.0, 0.0, 0.0) })
	{
		AddSplinePoint(Point, ESplineCoordinateSpace::Local, false);
		SetSplinePointType(GetNumberOfSplinePoints() - 1, ESplinePointType::Linear, false);
	}
	UpdateSpline();
}

void UCSCityPathSplineComponent::UpdateSpline()
{
	Super::UpdateSpline();
	if (IsTemplate()) return;
	if (ACSCityPathActor* Owner = Cast<ACSCityPathActor>(GetOwner())) Owner->Changed();
}

ACSCityPathActor::ACSCityPathActor()
{
	PrimaryActorTick.bCanEverTick = false;
	Path = CreateDefaultSubobject<UCSCityPathSplineComponent>(TEXT("Path"));
	RootComponent = Path;
}

TArray<TPair<FVector2D, FVector2D>> ACSCityPathActor::Pieces() const
{
	TArray<TPair<FVector2D, FVector2D>> Out;
	if (!Path || Path->GetNumberOfSplinePoints() < 2) return Out;
	const double Length = Path->GetSplineLength();
	const int32 Count = FMath::Max(FMath::CeilToInt32(Length / 200.0), 1);
	FVector2D Last(Path->GetLocationAtDistanceAlongSpline(0.0, ESplineCoordinateSpace::World));
	for (int32 I = 1; I <= Count; I++)
	{
		const FVector2D Next(Path->GetLocationAtDistanceAlongSpline(Length * I / Count, ESplineCoordinateSpace::World));
		Out.Add(TPair<FVector2D, FVector2D>(Last, Next));
		Last = Next;
	}
	return Out;
}

FBox2D ACSCityPathActor::Bounds() const
{
	FBox2D Box(ForceInit);
	for (const TPair<FVector2D, FVector2D>& Piece : Pieces())
	{
		Box += Piece.Key;
		Box += Piece.Value;
	}
	return Box.bIsValid ? Box.ExpandBy(double(Width) * 50.0) : Box;
}

void ACSCityPathActor::Changed()
{
	// Every building on the ground keeps off it (CSCityGround.h), over where it was and where it is now; the ground tiles compare what
	// bears on them. A cell more all round reaches the buildings it keeps its clearance from.
	UWorld* World = GetWorld();
	if (!World || IsTemplate()) return;
	// CityEditGpu G2: the paths kept on the GPU for the ground are made again (CSCityGroundResident.h).
	CSCity::PathsChanged();
	const FBox2D Now = Bounds();
	FBox2D Box = Now;
	if (LastBounds.bIsValid) Box += LastBounds;
	LastBounds = Now;
	if (Box.bIsValid) ACSCityFieldActor::GroundChanged(World, Box.ExpandBy(ACSCityFieldActor::CellCm));
}

void ACSCityPathActor::PostRegisterAllComponents()
{
	Super::PostRegisterAllComponents();
	Changed();
}

void ACSCityPathActor::Destroyed()
{
	Super::Destroyed();
	Changed();
}

#if WITH_EDITOR
void ACSCityPathActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	Changed();
}

void ACSCityPathActor::PostEditMove(bool bFinished)
{
	Super::PostEditMove(bFinished);
	Changed();
}

void ACSCityPathActor::PostEditUndo()
{
	Super::PostEditUndo();
	Changed();
}
#endif
