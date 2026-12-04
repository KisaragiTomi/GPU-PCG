#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFieldActor.h"
#include "CSCityFieldProps.h"
#include "CSCityGroundProps.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
using namespace CSCity;

// A profile of Mesh serving Types from Dirtiness to MaxDirtiness.
UCSCityGroundPropProfile* GroundPropTests_Profile(UStaticMesh* Mesh, std::initializer_list<int32> Types, int32 Dirtiness = 0, int32 MaxDirtiness = 15, float Weight = 1.0f)
{
	UCSCityGroundPropProfile* Profile = NewObject<UCSCityGroundPropProfile>();
	Profile->Mesh = Mesh;
	Profile->Types = TArray<int32>(Types);
	Profile->Dirtiness = Dirtiness;
	Profile->MaxDirtiness = MaxDirtiness;
	Profile->Weight = Weight;
	return Profile;
}

// A set of types 0 (nothing) to Count - 1.
UCSCityGroundPropSet* GroundPropTests_Set(int32 Count)
{
	UCSCityGroundPropSet* Set = NewObject<UCSCityGroundPropSet>();
	for (int32 Type = 0; Type < Count; Type++) Set->Types.AddDefaulted_GetRef().Name = *FString::Printf(TEXT("Type%d"), Type);
	return Set;
}

FCSCityPropTerm GroundPropTests_Term(ECSCityPropMeasure Measure, int32 Group, float A, float B, float C, float D)
{
	FCSCityPropTerm Term;
	Term.Measure = Measure;
	Term.Group = Group;
	Term.A = A;
	Term.B = B;
	Term.C = C;
	Term.D = D;
	return Term;
}

FGroundPropMeasures GroundPropTests_At(float Kerb, float Wall, float Dirt = 0.0f)
{
	FGroundPropMeasures Out;
	Out[ECSCityPropMeasure::KerbDist] = Kerb;
	Out[ECSCityPropMeasure::WallDist] = Wall;
	Out[ECSCityPropMeasure::Dirt] = Dirt;
	return Out;
}

uint32 GroundPropTests_Zones(std::initializer_list<ECSCityPropZone> Zones)
{
	uint32 Out = 0;
	for (const ECSCityPropZone Zone : Zones) Out |= GroundPropZoneBit(Zone);
	return Out;
}

// A bucket's props by their place in the set, "0,1".
FString GroundPropTests_Bucket(const FGroundPropTable& Table, int32 Type, int32 Dirt)
{
	return FString::JoinBy(Table.Bucket(Type, Dirt), TEXT(","), [&Table](int32 Prop) { return FString::FromInt(Table.Props[Prop].Entry); });
}

bool GroundPropTests_Says(const TArray<FString>& Problems, const TCHAR* Text)
{
	return Problems.ContainsByPredicate([Text](const FString& Problem) { return Problem.Contains(Text); });
}

// The prop cells set over a world box (a layer or more not -1), each by its cell and its type, density and dirt, as the field's copy on the
// GPU has them (read back; CityEditGpu G4: HashPropBox, which hashed them on the CPU, is gone). Empty with none.
TMap<FIntPoint, FVector3f> GroundPropTests_SetCells(const ACSCityFieldActor& Field, const FBox2D& Box)
{
	TMap<FIntPoint, FVector3f> Out;
	const FIntPoint First(FMath::FloorToInt32(Box.Min.X / PropCellCm), FMath::FloorToInt32(Box.Min.Y / PropCellCm));
	const FIntPoint Last(FMath::FloorToInt32(Box.Max.X / PropCellCm), FMath::FloorToInt32(Box.Max.Y / PropCellCm));
	for (const TPair<FIntPoint, TArray<FVector4f>>& Pair : ReadPropFieldForTest(Field.PropField()))
	{
		for (int32 Cell = 0; Cell < Pair.Value.Num(); Cell++)
		{
			const FIntPoint At = Pair.Key * PropPageCells + FIntPoint(Cell % PropPageCells, Cell / PropPageCells);
			const FVector4f& Value = Pair.Value[Cell];
			if (At.X < First.X || At.Y < First.Y || At.X > Last.X || At.Y > Last.Y || (Value.X < 0.0f && Value.Y < 0.0f && Value.Z < 0.0f)) continue;
			Out.Add(At, FVector3f(Value.X, Value.Y, Value.Z));
		}
	}
	return Out;
}

// Whether CheckProps says something of Profile (Text: that contains it; null: anything).
bool GroundPropTests_SaysOf(const TArray<FString>& Problems, const UCSCityGroundPropProfile* Profile, const TCHAR* Text)
{
	const FString Prefix = Profile->GetName() + TEXT(":");
	return Problems.ContainsByPredicate([&Prefix, Text](const FString& Problem) { return Problem.StartsWith(Prefix) && (!Text || Problem.Contains(Text)); });
}
}

// The ground props' tables (CSCityGroundProps.h): a layer's value becomes a tag with halves going up; each (type, dirt) bucket holds the
// props that serve the type at that dirt, else the type's nearest by dirt with the cleaner winning a tie, and a type with none places
// nothing and is reported; picks go by weight; the bounds are the mesh's, or the override, after the quarter turns; the hash follows what
// the placement reads and nothing else; the defaults fill in what the field leaves unset. Then the placement preferences: a term is a
// trapezoid with soft or hard edges, terms of a group multiply and the best group wins, no terms score 1, a measure with no source counts
// 1, the zones filter, and the three examples of the plan score as they should.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityGroundPropMatchTest, "PCGPlugins.CSRoadNet.City.GroundPropMatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityGroundPropMatchTest::RunTest(const FString& Parameters)
{
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!TestNotNull(TEXT("the engine's cube"), Cube)) return false;

	// Tags: floor(v + 0.5), clamped.
	TestEqual(TEXT("tag: 0.49 is 0"), GroundPropTag(0.49f), 0);
	TestEqual(TEXT("tag: 0.5 goes up"), GroundPropTag(0.5f), 1);
	TestEqual(TEXT("tag: 1.5 is 2"), GroundPropTag(1.5f), 2);
	TestEqual(TEXT("tag: 2.5 is 3, where rounding halves to even says 2"), GroundPropTag(2.5f), 3);
	TestEqual(TEXT("tag: 2.4999 is 2"), GroundPropTag(2.4999f), 2);
	TestEqual(TEXT("tag: below 0, 0"), GroundPropTag(-0.7f), 0);
	TestEqual(TEXT("tag: 15.5, 15"), GroundPropTag(15.5f), 15);
	TestEqual(TEXT("tag: 99, 15"), GroundPropTag(99.0f), 15);

	// Types 0..4. 0: a planter, clean to dirty, on type 1; 1: a bin from dirt 2 up on types 1 and 4, three times as likely; 2: a cart only
	// clean (0..1) on type 4; 3 and 4: type 2's at dirt 5..8 and 10..12. Type 3 has none.
	UCSCityGroundPropSet* Set = GroundPropTests_Set(5);
	Set->Props.Add(GroundPropTests_Profile(Cube, { 1 }));
	Set->Props.Add(GroundPropTests_Profile(Cube, { 1, 4 }, 2, 15, 3.0f));
	Set->Props.Add(GroundPropTests_Profile(Cube, { 4 }, 0, 1));
	Set->Props.Add(GroundPropTests_Profile(Cube, { 2 }, 5, 8));
	Set->Props.Add(GroundPropTests_Profile(Cube, { 2 }, 10, 12));
	TArray<FString> Problems;
	const FGroundPropTable Table = GroundPropTable(*Set, &Problems);
	TestEqual(TEXT("table: every prop in it"), Table.Props.Num(), 5);
	TestEqual(TEXT("bucket 1/0: the planter"), GroundPropTests_Bucket(Table, 1, 0), FString(TEXT("0")));
	TestEqual(TEXT("bucket 1/2: the planter and the bin"), GroundPropTests_Bucket(Table, 1, 2), FString(TEXT("0,1")));
	TestEqual(TEXT("bucket 1/15: the same"), GroundPropTests_Bucket(Table, 1, 15), FString(TEXT("0,1")));
	TestEqual(TEXT("bucket 4/1: the cart"), GroundPropTests_Bucket(Table, 4, 1), FString(TEXT("2")));
	TestEqual(TEXT("bucket 4/2: the bin"), GroundPropTests_Bucket(Table, 4, 2), FString(TEXT("1")));
	TestEqual(TEXT("bucket 2/6: in range"), GroundPropTests_Bucket(Table, 2, 6), FString(TEXT("3")));
	TestEqual(TEXT("fallback 2/0: the nearest range, above"), GroundPropTests_Bucket(Table, 2, 0), FString(TEXT("3")));
	TestEqual(TEXT("fallback 2/9: one away either side, the cleaner"), GroundPropTests_Bucket(Table, 2, 9), FString(TEXT("3")));
	TestEqual(TEXT("fallback 2/14: the nearest range, below"), GroundPropTests_Bucket(Table, 2, 14), FString(TEXT("4")));
	TestEqual(TEXT("type 3: nothing"), GroundPropTests_Bucket(Table, 3, 5), FString());
	TestEqual(TEXT("type 0: nothing"), GroundPropTests_Bucket(Table, 0, 0), FString());
	TestTrue(TEXT("type 3: reported"), GroundPropTests_Says(Problems, TEXT("type 3 ")));
	TestEqual(TEXT("pick 1/2 at 0.1: the planter, a quarter of the weight"), Table.Pick(1, 2, 0.1f), 0);
	TestEqual(TEXT("pick 1/2 at 0.3: the bin"), Table.Pick(1, 2, 0.3f), 1);
	TestEqual(TEXT("pick 1/2 at 0.999: the bin"), Table.Pick(1, 2, 0.999f), 1);
	TestEqual(TEXT("pick 3/5: none"), Table.Pick(3, 5, 0.5f), int32(INDEX_NONE));

	// Bounds: the mesh's box, or the override, turned.
	UCSCityGroundPropProfile* Turned = GroundPropTests_Profile(Cube, { 1 });
	TestTrue(TEXT("bounds: the mesh's"), GroundPropBounds(*Turned).Equals(Cube->GetBoundingBox(), 0.01));
	Turned->bOverrideBounds = true;
	Turned->Bounds = FBox(FVector(0.0, 0.0, 0.0), FVector(300.0, 100.0, 50.0));
	TestTrue(TEXT("bounds: overridden"), GroundPropBounds(*Turned).Equals(FBox(FVector(0.0, 0.0, 0.0), FVector(300.0, 100.0, 50.0)), 0.01));
	Turned->QuarterTurns = 1;
	TestTrue(TEXT("bounds: a turn, (x, y) to (-y, x)"), GroundPropBounds(*Turned).Equals(FBox(FVector(-100.0, 0.0, 0.0), FVector(0.0, 300.0, 50.0)), 0.01));
	Turned->QuarterTurns = 2;
	TestTrue(TEXT("bounds: two"), GroundPropBounds(*Turned).Equals(FBox(FVector(-300.0, -100.0, 0.0), FVector(0.0, 0.0, 50.0)), 0.01));
	Turned->QuarterTurns = 3;
	TestTrue(TEXT("bounds: three"), GroundPropBounds(*Turned).Equals(FBox(FVector(0.0, -300.0, 0.0), FVector(100.0, 0.0, 50.0)), 0.01));
	Set->Props.Add(Turned);
	Problems.Reset();
	const FGroundPropTable WithTurned = GroundPropTable(*Set, &Problems);
	TestTrue(TEXT("bounds: in the table as turned"), WithTurned.Props.Num() == 6 && WithTurned.Props[5].Bounds.Equals(FBox(FVector(0.0, -300.0, 0.0), FVector(100.0, 0.0, 50.0)), 0.01));

	// Layer -1 by the footprint: 1 m2 and up a big piece, 0.1 m2 and up a bin, litter below; a layer set is kept.
	auto TurnedLayer = [&]()
	{
		const FGroundPropTable Now = GroundPropTable(*Set, &Problems);
		return Now.Props.Num() == 6 ? Now.Props[5].Layer : INDEX_NONE;
	};
	TestEqual(TEXT("layer: 3 m2 is a big piece"), TurnedLayer(), 0);
	Turned->Bounds = FBox(FVector(-24.0, -24.0, 0.0), FVector(24.0, 24.0, 90.0));
	TestEqual(TEXT("layer: a bin's 0.23 m2 is a bin"), TurnedLayer(), 1);
	Turned->Bounds = FBox(FVector(-10.0, -10.0, 0.0), FVector(10.0, 10.0, 1.0));
	TestEqual(TEXT("layer: 0.04 m2 is litter"), TurnedLayer(), 2);
	Turned->Layer = 0;
	TestEqual(TEXT("layer: as set"), TurnedLayer(), 0);
	Set->Props.Pop();

	// The hash: the same set, the same hash; what the placement reads changes it, names and map colours do not.
	const uint64 Hash = GroundPropTable(*Set, &Problems).Hash;
	auto HashNow = [&]() { return GroundPropTable(*Set, &Problems).Hash; };
	TestTrue(TEXT("hash: again the same"), HashNow() == Hash);
	Set->Types[1].MapColor = FColor::Red;
	Set->Types[1].Name = TEXT("Renamed");
	TestTrue(TEXT("hash: a name and a map colour are not placement"), HashNow() == Hash);
	Set->Props[0]->Clearance += 5.0f;
	TestTrue(TEXT("hash: a clearance"), HashNow() != Hash);
	Set->Props[0]->Clearance -= 5.0f;
	TestTrue(TEXT("hash: put back"), HashNow() == Hash);
	Set->Seed = 7;
	TestTrue(TEXT("hash: the seed"), HashNow() != Hash);
	Set->Seed = 0;
	Set->Props.Swap(3, 4);
	TestTrue(TEXT("hash: the props' order"), HashNow() != Hash);
	Set->Props.Swap(3, 4);
	Set->Props[2]->bOverrideBounds = true;
	TestTrue(TEXT("hash: the bounds"), HashNow() != Hash);
	Set->Props[2]->bOverrideBounds = false;
	Set->Props[1]->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::KerbDist, 0, 0.0f, 10.0f, 100.0f, 200.0f));
	const uint64 WithTerm = HashNow();
	TestTrue(TEXT("hash: a term"), WithTerm != Hash);
	Set->Props[1]->Terms[0].B = 20.0f;
	TestTrue(TEXT("hash: a term's edge"), HashNow() != WithTerm);
	Set->Props[1]->Terms.Reset();
	TestTrue(TEXT("hash: as it was"), HashNow() == Hash);

	// Defaults: types 0..4, the third style's ground the snack street (4).
	Set->AutoType = 1;
	Set->AutoDensity = 0.07f;
	Set->StyleTypes = { -1, -1, 4 };
	Set->Types[1].DefaultDirtiness = 1;
	Set->Types[2].DefaultDensity = 0.4f;
	Set->Types[4].DefaultDensity = 0.8f;
	Set->Types[4].DefaultDirtiness = 3;
	const FGroundPropTable Defaults = GroundPropTable(*Set, &Problems);
	FGroundPropCell Cell = Defaults.ResolveCell(-1.0f, -1.0f, -1.0f, 0);
	TestTrue(TEXT("unset, no style: AutoType at AutoDensity"), Cell.Type == 1 && FMath::IsNearlyEqual(Cell.Density, 0.07f) && FMath::IsNearlyEqual(Cell.Dirt, 1.0f));
	Cell = Defaults.ResolveCell(-1.0f, -1.0f, -1.0f, 2);
	TestTrue(TEXT("unset over style 2: its type and the type's defaults"), Cell.Type == 4 && FMath::IsNearlyEqual(Cell.Density, 0.8f) && FMath::IsNearlyEqual(Cell.Dirt, 3.0f));
	Cell = Defaults.ResolveCell(-1.0f, -1.0f, -1.0f, 7);
	TestEqual(TEXT("a style past StyleTypes: AutoType"), Cell.Type, 1);
	Cell = Defaults.ResolveCell(2.0f, -1.0f, -1.0f, 2);
	TestTrue(TEXT("a painted type wins, its own default density"), Cell.Type == 2 && FMath::IsNearlyEqual(Cell.Density, 0.4f));
	Cell = Defaults.ResolveCell(-1.0f, 0.3f, 2.5f, 0);
	TestTrue(TEXT("painted density and dirt win over AutoDensity"), Cell.Type == 1 && FMath::IsNearlyEqual(Cell.Density, 0.3f) && FMath::IsNearlyEqual(Cell.Dirt, 2.5f));

	// CheckProps: a sound set says nothing.
	UCSCityGroundPropSet* Sound = GroundPropTests_Set(2);
	Sound->Props.Add(GroundPropTests_Profile(Cube, { 1 }));
	Sound->CheckProps();
	TestEqual(TEXT("check: a sound set has nothing to say"), Sound->Problems.Num(), 0);

	// Terms: soft edges, hard edges, ">= x".
	TestEqual(TEXT("term: below A"), GroundPropTrapezoid(-1.0f, 0.0f, 10.0f, 20.0f, 30.0f), 0.0f);
	TestEqual(TEXT("term: at A, soft"), GroundPropTrapezoid(0.0f, 0.0f, 10.0f, 20.0f, 30.0f), 0.0f);
	TestEqual(TEXT("term: rising"), GroundPropTrapezoid(5.0f, 0.0f, 10.0f, 20.0f, 30.0f), 0.5f);
	TestEqual(TEXT("term: at B"), GroundPropTrapezoid(10.0f, 0.0f, 10.0f, 20.0f, 30.0f), 1.0f);
	TestEqual(TEXT("term: at C"), GroundPropTrapezoid(20.0f, 0.0f, 10.0f, 20.0f, 30.0f), 1.0f);
	TestEqual(TEXT("term: falling"), GroundPropTrapezoid(25.0f, 0.0f, 10.0f, 20.0f, 30.0f), 0.5f);
	TestEqual(TEXT("term: at D, soft"), GroundPropTrapezoid(30.0f, 0.0f, 10.0f, 20.0f, 30.0f), 0.0f);
	TestEqual(TEXT("term: past D"), GroundPropTrapezoid(31.0f, 0.0f, 10.0f, 20.0f, 30.0f), 0.0f);
	TestEqual(TEXT("hard: just under"), GroundPropTrapezoid(9.99f, 10.0f, 10.0f, 20.0f, 20.0f), 0.0f);
	TestEqual(TEXT("hard: the lower edge counts"), GroundPropTrapezoid(10.0f, 10.0f, 10.0f, 20.0f, 20.0f), 1.0f);
	TestEqual(TEXT("hard: the upper edge counts"), GroundPropTrapezoid(20.0f, 10.0f, 10.0f, 20.0f, 20.0f), 1.0f);
	TestEqual(TEXT("hard: just over"), GroundPropTrapezoid(20.01f, 10.0f, 10.0f, 20.0f, 20.0f), 0.0f);
	TestEqual(TEXT(">= 150: 149"), GroundPropTrapezoid(149.0f, 150.0f, 150.0f, 1.0e6f, 1.0e6f), 0.0f);
	TestEqual(TEXT(">= 150: 150"), GroundPropTrapezoid(150.0f, 150.0f, 150.0f, 1.0e6f, 1.0e6f), 1.0f);
	TestEqual(TEXT(">= 150: 50 m"), GroundPropTrapezoid(5000.0f, 150.0f, 150.0f, 1.0e6f, 1.0e6f), 1.0f);

	// One profile's score, as the table gives it.
	auto Score = [&](UCSCityGroundPropProfile* Profile, ECSCityPropZone Zone, const FGroundPropMeasures& At, uint32 Available)
	{
		UCSCityGroundPropSet* One = GroundPropTests_Set(2);
		One->Props.Add(Profile);
		TArray<FString> Ignored;
		const FGroundPropTable OneTable = GroundPropTable(*One, &Ignored);
		return OneTable.Props.Num() == 1 ? OneTable.Score(0, Zone, At, Available) : -1.0f;
	};
	const ECSCityPropZone V1 = GroundPropZoneV1;

	// And within a group, or across groups: the dirt term is listed first, in a group of its own.
	UCSCityGroundPropProfile* Logic = GroundPropTests_Profile(Cube, { 1 });
	Logic->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::Dirt, 1, 0.0f, 4.0f, 15.0f, 15.0f));
	Logic->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::KerbDist, 0, 0.0f, 100.0f, 1.0e6f, 1.0e6f));
	Logic->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::WallDist, 0, 0.0f, 100.0f, 1.0e6f, 1.0e6f));
	TestEqual(TEXT("or: the better group (0.5 x 0.5 against 0.75)"), Score(Logic, V1, GroundPropTests_At(50.0f, 50.0f, 3.0f), GroundPropMeasuresV1), 0.75f);
	TestEqual(TEXT("and: both halves of group 0 (0.25), group 1 as low"), Score(Logic, V1, GroundPropTests_At(50.0f, 50.0f, 1.0f), GroundPropMeasuresV1), 0.25f);
	TestEqual(TEXT("and: one of group 0 full"), Score(Logic, V1, GroundPropTests_At(100.0f, 50.0f, 1.0f), GroundPropMeasuresV1), 0.5f);
	UCSCityGroundPropProfile* Plain = GroundPropTests_Profile(Cube, { 1 });
	TestEqual(TEXT("no terms: 1"), Score(Plain, V1, GroundPropTests_At(0.0f, 0.0f), GroundPropMeasuresV1), 1.0f);

	// Zones: Forecourt and Plaza by default.
	TestEqual(TEXT("zones: Plaza by default"), Score(Plain, ECSCityPropZone::Plaza, GroundPropTests_At(0.0f, 0.0f), GroundPropMeasuresV1), 1.0f);
	TestEqual(TEXT("zones: not Furniture"), Score(Plain, ECSCityPropZone::Furniture, GroundPropTests_At(0.0f, 0.0f), GroundPropMeasuresV1), 0.0f);
	TestEqual(TEXT("zones: not Through"), Score(Plain, ECSCityPropZone::Through, GroundPropTests_At(0.0f, 0.0f), GroundPropMeasuresV1), 0.0f);

	// The plan's trash bin: by the kerb (group 1) or by a wall (group 2).
	UCSCityGroundPropProfile* Bin = GroundPropTests_Profile(Cube, { 1 });
	Bin->Zones = int32(GroundPropTests_Zones({ ECSCityPropZone::Furniture, ECSCityPropZone::Frontage, ECSCityPropZone::Forecourt }));
	Bin->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::KerbDist, 1, 20.0f, 40.0f, 80.0f, 120.0f));
	Bin->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::WallDist, 2, 0.0f, 5.0f, 40.0f, 80.0f));
	Bin->Facing = ECSCityPropFacing::BackToNearestEdge;
	Bin->SpacingGroup = TEXT("TrashBin");
	Bin->GroupSpacing = 1500.0f;
	TestEqual(TEXT("bin: by the kerb"), Score(Bin, V1, GroundPropTests_At(60.0f, 500.0f), GroundPropMeasuresV1), 1.0f);
	TestEqual(TEXT("bin: by a wall"), Score(Bin, V1, GroundPropTests_At(300.0f, 20.0f), GroundPropMeasuresV1), 1.0f);
	TestEqual(TEXT("bin: by neither"), Score(Bin, V1, GroundPropTests_At(300.0f, 300.0f), GroundPropMeasuresV1), 0.0f);
	TestEqual(TEXT("bin: a metre from the kerb"), Score(Bin, V1, GroundPropTests_At(100.0f, 300.0f), GroundPropMeasuresV1), 0.5f);
	TestEqual(TEXT("bin: too near the kerb"), Score(Bin, V1, GroundPropTests_At(30.0f, 300.0f), GroundPropMeasuresV1), 0.5f);
	TestEqual(TEXT("bin: half by each, the better"), Score(Bin, V1, GroundPropTests_At(100.0f, 60.0f), GroundPropMeasuresV1), 0.5f);
	TestEqual(TEXT("bin: in Frontage"), Score(Bin, ECSCityPropZone::Frontage, GroundPropTests_At(60.0f, 500.0f), GroundPropMeasuresV1), 1.0f);
	TestEqual(TEXT("bin: not in Through"), Score(Bin, ECSCityPropZone::Through, GroundPropTests_At(60.0f, 500.0f), GroundPropMeasuresV1), 0.0f);
	TestEqual(TEXT("bin: not on a plaza"), Score(Bin, ECSCityPropZone::Plaza, GroundPropTests_At(60.0f, 500.0f), GroundPropMeasuresV1), 0.0f);

	// The plan's phone booth: by the kerb and 1.5 m or more from any wall.
	UCSCityGroundPropProfile* Booth = GroundPropTests_Profile(Cube, { 1 });
	Booth->Zones = int32(GroundPropTests_Zones({ ECSCityPropZone::Furniture, ECSCityPropZone::Forecourt }));
	Booth->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::KerbDist, 0, 30.0f, 50.0f, 100.0f, 140.0f));
	Booth->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::WallDist, 0, 150.0f, 150.0f, 1.0e6f, 1.0e6f));
	Booth->Facing = ECSCityPropFacing::BackToKerb;
	Booth->SpacingGroup = TEXT("PhoneBooth");
	Booth->GroupSpacing = 8000.0f;
	TestEqual(TEXT("booth: by the kerb, off the walls"), Score(Booth, V1, GroundPropTests_At(75.0f, 200.0f), GroundPropMeasuresV1), 1.0f);
	TestEqual(TEXT("booth: 1.49 m from a wall"), Score(Booth, V1, GroundPropTests_At(75.0f, 149.0f), GroundPropMeasuresV1), 0.0f);
	TestEqual(TEXT("booth: 1.5 m from a wall"), Score(Booth, V1, GroundPropTests_At(75.0f, 150.0f), GroundPropMeasuresV1), 1.0f);
	TestEqual(TEXT("booth: 1.2 m from the kerb"), Score(Booth, V1, GroundPropTests_At(120.0f, 400.0f), GroundPropMeasuresV1), 0.5f);
	TestEqual(TEXT("booth: on the kerb"), Score(Booth, V1, GroundPropTests_At(20.0f, 400.0f), GroundPropMeasuresV1), 0.0f);
	TestEqual(TEXT("booth: not in Frontage"), Score(Booth, ECSCityPropZone::Frontage, GroundPropTests_At(75.0f, 200.0f), GroundPropMeasuresV1), 0.0f);

	// The plan's vending machine: against a wall and 1.8 m or more from the kerb.
	UCSCityGroundPropProfile* Vending = GroundPropTests_Profile(Cube, { 1 });
	Vending->Zones = int32(GroundPropTests_Zones({ ECSCityPropZone::Frontage, ECSCityPropZone::Forecourt }));
	Vending->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::WallDist, 0, 0.0f, 2.0f, 15.0f, 30.0f));
	Vending->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::KerbDist, 0, 180.0f, 180.0f, 1.0e6f, 1.0e6f));
	Vending->Facing = ECSCityPropFacing::BackToWall;
	Vending->ClusterCount = FInt32Interval(1, 3);
	Vending->ClusterGap = 0.0f;
	Vending->SpacingGroup = TEXT("Vending");
	Vending->GroupSpacing = 1000.0f;
	TestEqual(TEXT("vending: against a wall"), Score(Vending, V1, GroundPropTests_At(500.0f, 10.0f), GroundPropMeasuresV1), 1.0f);
	TestEqual(TEXT("vending: a centimetre off"), Score(Vending, V1, GroundPropTests_At(500.0f, 1.0f), GroundPropMeasuresV1), 0.5f);
	TestEqual(TEXT("vending: 22.5 cm off"), Score(Vending, V1, GroundPropTests_At(500.0f, 22.5f), GroundPropMeasuresV1), 0.5f);
	TestEqual(TEXT("vending: 40 cm off"), Score(Vending, V1, GroundPropTests_At(500.0f, 40.0f), GroundPropMeasuresV1), 0.0f);
	TestEqual(TEXT("vending: 1.79 m from the kerb"), Score(Vending, V1, GroundPropTests_At(179.0f, 10.0f), GroundPropMeasuresV1), 0.0f);
	TestEqual(TEXT("vending: 1.8 m from the kerb"), Score(Vending, V1, GroundPropTests_At(180.0f, 10.0f), GroundPropMeasuresV1), 1.0f);
	TestEqual(TEXT("vending: not in Furniture"), Score(Vending, ECSCityPropZone::Furniture, GroundPropTests_At(500.0f, 10.0f), GroundPropMeasuresV1), 0.0f);

	// A measure with no source counts 1: a door term on the vending machine, out of its range here.
	Vending->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::DoorDist, 0, 80.0f, 100.0f, 400.0f, 600.0f));
	FGroundPropMeasures Door = GroundPropTests_At(500.0f, 10.0f);
	Door[ECSCityPropMeasure::DoorDist] = 20.0f;
	TestEqual(TEXT("inert: no door source, 1"), Score(Vending, V1, Door, GroundPropMeasuresV1), 1.0f);
	const uint32 WithDoors = GroundPropMeasuresV1 | GroundPropMeasureBit(ECSCityPropMeasure::DoorDist);
	TestEqual(TEXT("inert: with a source, too near the door"), Score(Vending, V1, Door, WithDoors), 0.0f);
	Door[ECSCityPropMeasure::DoorDist] = 250.0f;
	TestEqual(TEXT("inert: with a source, a good way from it"), Score(Vending, V1, Door, WithDoors), 1.0f);

	// What CheckProps says of them: the vending machine's inert terms, a group of nothing else, and a bin that v1 never places.
	UCSCityGroundPropSet* Examples = GroundPropTests_Set(2);
	UCSCityGroundPropProfile* Lingering = GroundPropTests_Profile(Cube, { 1 });
	Lingering->Terms.Add(GroundPropTests_Term(ECSCityPropMeasure::Linger, 3, 0.0f, 1.0f, 10.0f, 10.0f));
	UCSCityGroundPropProfile* Kerbside = GroundPropTests_Profile(Cube, { 1 });
	Kerbside->Zones = int32(GroundPropTests_Zones({ ECSCityPropZone::Furniture }));
	for (UCSCityGroundPropProfile* Profile : { Bin, Booth, Vending, Lingering, Kerbside }) Examples->Props.Add(Profile);
	Problems.Reset();
	const FGroundPropTable ExampleTable = GroundPropTable(*Examples, &Problems);
	TestTrue(TEXT("check: the vending machine's door term"), GroundPropTests_SaysOf(Problems, Vending, TEXT("DoorDist")));
	TestTrue(TEXT("check: a group of nothing else"), GroundPropTests_SaysOf(Problems, Lingering, TEXT("group 3")));
	TestTrue(TEXT("check: kept out of Forecourt, not placed yet"), GroundPropTests_SaysOf(Problems, Kerbside, TEXT("Forecourt")));
	TestFalse(TEXT("check: nothing of the bin"), GroundPropTests_SaysOf(Problems, Bin, nullptr));
	TestFalse(TEXT("check: nothing of the booth"), GroundPropTests_SaysOf(Problems, Booth, nullptr));
	// Spacing groups by name, in the order the set first names them; none for a prop without one.
	const bool bGroups = ExampleTable.Props.Num() == 5 && ExampleTable.Props[0].SpacingGroup == 0 && ExampleTable.Props[1].SpacingGroup == 1 && ExampleTable.Props[2].SpacingGroup == 2 && ExampleTable.Props[3].SpacingGroup == INDEX_NONE;
	TestTrue(TEXT("spacing: a group a name"), bGroups && FMath::IsNearlyEqual(ExampleTable.Props[1].GroupSpacing, 8000.0f));
	return true;
}

// The field's prop layers (CSCityFieldActor.h): a stroke of a type paints within its radius, hard, and shows on the map at once; it leaves
// the field's own pages, cells and GpuField as they were, in fresh ground as much as over painted cells, and changes the prop cells (as
// read back from their copy on the GPU) only over the stroke. Density fades with softness and passing again does not build it up; a box sets dirt; the GPU copy is a page table and
// a float4 a cell (CityEditGpu G4: a copy of their pool on the GPU, read back here), made again only when something changed; -1 takes a
// layer off, and Erase Box and Clear take them all.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityPropFieldTest, "PCGPlugins.CSRoadNet.City.PropField",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityPropFieldTest::RunTest(const FString& Parameters)
{
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSCityFieldActor* Field = World->SpawnActor<ACSCityFieldActor>();
	if (!TestNotNull(TEXT("field"), Field)) return false;
	TestTrue(TEXT("nothing painted: no prop pages, no copy"), Field->NumPropPages == 0 && !Field->PropField().IsValid());

	// The field's own layers painted round Here, nothing at Far.
	const FVector2D Here(3400.0, 3400.0);
	const FVector2D Far(30200.0, 3400.0);
	Field->SetCornerStyleInBox(Here - FVector2D(2000.0), Here + FVector2D(2000.0), ECSCityCornerStyle::Chamfer);
	const FBox2D Around(Here - FVector2D(3000.0), Here + FVector2D(3000.0));
	const FBox2D Away(Far - FVector2D(3000.0), Far + FVector2D(3000.0));
	// The box is written on the GPU: NumPages counts the CPU's copy, so it is read once that copy is back.
	Field->EnsureCpuCopy();
	const int32 Pages = Field->NumPages;
	const TSharedPtr<CSCity::FFacadeFieldGpu> Gpu = Field->GpuField();
	// The field's cells as the CPU's copy has them (GpuField, made again whenever any of its pages changes, is the rest of the probe).
	auto Painted = [Field](const FVector2D& At) { return Field->CornerStyleAt(At) == ECSCityCornerStyle::Chamfer; };
	TestTrue(TEXT("the field's layers: painted here, not far off"), Painted(Here) && !Painted(Far) && Gpu.IsValid());

	// A type, 12 m round Here.
	Field->BrushChannel = ECSCityFieldChannel::PropType;
	Field->BrushRadius = 12.0f;
	Field->BrushPropType = 4;
	Field->PaintDab(Here);
	TestEqual(TEXT("type: the middle"), Field->PropTypeAt(Here), 4);
	TestEqual(TEXT("type: within the radius"), Field->PropTypeAt(Here + FVector2D(800.0, 0.0)), 4);
	TestEqual(TEXT("type: out of it"), Field->PropTypeAt(Here + FVector2D(1600.0, 0.0)), -1);
	TestTrue(TEXT("type: on the map at once"), Field->MapTiles() > 0);
	Field->EndPaintStroke();
	// CityEditGpu G4: painted on the GPU, the CPU's copy following when it is back.
	Field->EnsureCpuCopy();
	TestTrue(TEXT("type: pages of its own"), Field->NumPropPages >= 1);
	TestEqual(TEXT("type: the field's pages as they were"), Field->NumPages, Pages);
	TestTrue(TEXT("type: the field's cells as they were"), Painted(Here) && !Painted(Far));
	TestTrue(TEXT("type: GpuField as it was"), Field->GpuField() == Gpu);
	const TMap<FIntPoint, FVector3f> PropsHere = GroundPropTests_SetCells(*Field, Around);
	TestTrue(TEXT("type: set over the stroke"), PropsHere.Num() > 0);
	TestEqual(TEXT("type: nothing set far off"), GroundPropTests_SetCells(*Field, Away).Num(), 0);

	// The first stroke in fresh ground makes no page of the field's: nothing of the field's painted there.
	Field->PaintDab(Far);
	Field->EndPaintStroke();
	TestFalse(TEXT("fresh ground: the field's cells still unpainted"), Painted(Far));
	TestEqual(TEXT("fresh ground: the field's pages as they were"), Field->NumPages, Pages);
	TestTrue(TEXT("fresh ground: GpuField as it was"), Field->GpuField() == Gpu);
	TestTrue(TEXT("fresh ground: set there"), GroundPropTests_SetCells(*Field, Away).Num() > 0);
	TestTrue(TEXT("fresh ground: not here"), GroundPropTests_SetCells(*Field, Around).OrderIndependentCompareEqual(PropsHere));

	// Density with half the radius soft: 8 m out of 12 is two thirds, and stays so however often the stroke passes.
	Field->BrushChannel = ECSCityFieldChannel::PropDensity;
	Field->BrushPropDensity = 1.0f;
	Field->BrushPropSoftness = 0.5f;
	Field->PaintDab(Here);
	const float Faded = Field->PropDensityAt(Here + FVector2D(800.0, 0.0));
	Field->PaintDab(Here);
	Field->PaintDab(Here);
	Field->EndPaintStroke();
	TestEqual(TEXT("density: the middle"), Field->PropDensityAt(Here), 1.0f);
	TestEqual(TEXT("density: 4 m out, still full"), Field->PropDensityAt(Here + FVector2D(400.0, 0.0)), 1.0f);
	TestEqual(TEXT("density: 8 m out, two thirds"), Faded, 2.0f / 3.0f, 1.0e-4f);
	TestEqual(TEXT("density: passing again does not build it up"), Field->PropDensityAt(Here + FVector2D(800.0, 0.0)), Faded, 1.0e-4f);
	TestEqual(TEXT("density: at the edge, none"), Field->PropDensityAt(Here + FVector2D(1200.0, 0.0)), -1.0f);
	TestTrue(TEXT("density: the field's cells as they were"), Painted(Here) && Field->NumPages == Pages && Field->GpuField() == Gpu);

	// Dirt in a box, then the copy for the GPU.
	Field->SetPropDirtInBox(Here - FVector2D(100.0), Here + FVector2D(100.0), 2.0f);
	TestEqual(TEXT("dirt: set"), Field->PropDirtAt(Here), 2.0f);
	TestTrue(TEXT("dirt: GpuField as it was"), Field->GpuField() == Gpu);
	const TSharedPtr<CSCity::FPropFieldGpu> Copy = Field->PropField();
	if (TestTrue(TEXT("copy: made"), Copy.IsValid()))
	{
		const TMap<FIntPoint, TArray<FVector4f>> Read = CSCity::ReadPropFieldForTest(Copy);
		TestEqual(TEXT("copy: every page, a float4 a cell"), Read.Num(), Field->NumPropPages);
		const int32 X = FMath::FloorToInt32(Here.X / 400.0);
		const int32 Y = FMath::FloorToInt32(Here.Y / 400.0);
		const TArray<FVector4f>* Page = Read.Find(FIntPoint(X >> 4, Y >> 4));
		if (TestTrue(TEXT("copy: the page in the table"), Page != nullptr && Page->Num() == 256))
		{
			const FVector4f Cell = (*Page)[(Y & 15) * 16 + (X & 15)];
			TestTrue(TEXT("copy: type, density and dirt"), Cell.X == 4.0f && Cell.Y == 1.0f && Cell.Z == 2.0f);
		}
		TestTrue(TEXT("copy: kept while nothing changes"), Field->PropField() == Copy);
	}
	Field->SetPropDirtInBox(Here - FVector2D(100.0), Here + FVector2D(100.0), 3.0f);
	TestTrue(TEXT("copy: made again after a change"), Field->PropField() != Copy);

	// Taken off: -1 with the brush, then Erase Box, then Clear Field.
	Field->BrushChannel = ECSCityFieldChannel::PropType;
	Field->BrushPropType = -1;
	Field->PaintDab(Far);
	Field->EndPaintStroke();
	TestEqual(TEXT("off: the type there"), Field->PropTypeAt(Far), -1);
	TestEqual(TEXT("off: nothing set there again"), GroundPropTests_SetCells(*Field, Away).Num(), 0);
	Field->SetActorLocation(FVector(Here, 0.0));
	Field->EraseBox();
	Field->EnsureCpuCopy();
	TestEqual(TEXT("erase box: every prop layer off"), Field->NumPropPages, 0);
	TestEqual(TEXT("erase box: nothing set, as before any stroke"), GroundPropTests_SetCells(*Field, Around).Num(), 0);
	TestTrue(TEXT("erase box: no copy"), !Field->PropField().IsValid());
	Field->SetPropTypeInBox(Far - FVector2D(100.0), Far + FVector2D(100.0), 2);
	TestEqual(TEXT("box: set"), Field->PropTypeAt(Far), 2);
	Field->ClearField();
	TestEqual(TEXT("cleared: no prop pages"), Field->NumPropPages, 0);
	TestEqual(TEXT("cleared: the type gone"), Field->PropTypeAt(Far), -1);
	return true;
}

#endif
