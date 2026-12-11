#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityAttachmentProfile.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "Engine/StaticMesh.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace
{
// A Night City prop's profile (Scripts/NightCity/MakeNCSimpleAttachmentAssets.py) copied, so that the test sets its placement.
UCSCityAttachmentProfile* FacadeAttachTests_Piece(const TCHAR* Name, FName Category, float Preferred, float Spread, float Lowest, UCSCityAttachmentProfile* Support = nullptr)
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

// A Night City kit (Scripts/NightCity/MakeNCSimpleModules.py) copied, carrying air conditioners on brackets at any height from
// 2.5 m and two signs most at home at 3.8 m: the unit is entry 0.
UCSCityFacadeKit* FacadeAttachTests_Kit(const TCHAR* Name, float Density)
{
	const FString Path = FString::Printf(TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/%s.%s"), Name, Name);
	UCSCityFacadeKit* Source = LoadObject<UCSCityFacadeKit>(nullptr, *Path);
	UCSCityAttachmentProfile* Bracket = FacadeAttachTests_Piece(TEXT("AC_Bracket_W88"), NAME_None, 0.0f, 0.0f, 0.0f);
	UCSCityAttachmentProfile* Unit = FacadeAttachTests_Piece(TEXT("AC_D_W83"), TEXT("AirConditioner"), 0.0f, 0.0f, 250.0f, Bracket);
	UCSCityAttachmentProfile* Arm = FacadeAttachTests_Piece(TEXT("Sign_NeonArm_W80"), TEXT("sign"), 380.0f, 150.0f, 250.0f);
	UCSCityAttachmentProfile* Board = FacadeAttachTests_Piece(TEXT("Sign_Board_W300"), TEXT("Sign"), 380.0f, 150.0f, 250.0f);
	if (!Source || !Bracket || !Unit || !Arm || !Board) return nullptr;
	UCSCityFacadeKit* Kit = DuplicateObject<UCSCityFacadeKit>(Source, GetTransientPackage());
	Kit->Attachments.Reset();
	for (const TPair<UCSCityAttachmentProfile*, float>& Entry : { TPair<UCSCityAttachmentProfile*, float>(Unit, 2.0f), TPair<UCSCityAttachmentProfile*, float>(Arm, 1.0f), TPair<UCSCityAttachmentProfile*, float>(Board, 1.0f) })
	{
		FCSCityFacadeAttachment& Attachment = Kit->Attachments.AddDefaulted_GetRef();
		Attachment.Piece = Entry.Key;
		Attachment.Weight = Entry.Value;
	}
	Kit->AttachmentDensity = Density;
	return Kit;
}

// Whether two kept pieces' boxes (the building's frame) come closer than the larger clearance less Slack: the passes' own test.
bool FacadeAttachTests_Meet(const CSCity::FFacadeAttachmentPlaced& A, const CSCity::FFacadeAttachmentPlaced& B, double Slack)
{
	const double Margin = FMath::Max(A.Clearance, B.Clearance) - Slack;
	if (FMath::Abs(A.Centre.Z - B.Centre.Z) >= A.Half.Z + B.Half.Z + Margin) return false;
	// A box's X is into its wall.
	const FVector2D AX = -FVector2D(A.Out).GetSafeNormal();
	const FVector2D BX = -FVector2D(B.Out).GetSafeNormal();
	const FVector2D AY(-AX.Y, AX.X);
	const FVector2D BY(-BX.Y, BX.X);
	const FVector2D D = FVector2D(B.Centre) - FVector2D(A.Centre);
	for (const FVector2D& Axis : { AX, AY, BX, BY })
	{
		const double Reach = A.Half.X * FMath::Abs(AX.Dot(Axis)) + A.Half.Y * FMath::Abs(AY.Dot(Axis)) + B.Half.X * FMath::Abs(BX.Dot(Axis)) + B.Half.Y * FMath::Abs(BY.Dot(Axis));
		if (FMath::Abs(D.Dot(Axis)) >= Reach + Margin) return false;
	}
	return true;
}

int32 FacadeAttachTests_Meeting(const CSCity::FFacadeLayout& Layout)
{
	int32 Meeting = 0;
	for (int32 A = 0; A < Layout.Attachments.Num(); A++)
	{
		for (int32 B = A + 1; B < Layout.Attachments.Num(); B++) Meeting += FacadeAttachTests_Meet(Layout.Attachments[A], Layout.Attachments[B], 0.1) ? 1 : 0;
	}
	return Meeting;
}

// The kept pieces' anchors, rounded and sorted: the same set whatever order the GPU wrote them in.
TArray<FIntVector> FacadeAttachTests_Anchors(const CSCity::FFacadeLayout& Layout)
{
	TArray<FIntVector> Out;
	for (const CSCity::FFacadeAttachmentPlaced& Placed : Layout.Attachments) Out.Add(FIntVector(FMath::RoundToInt32(Placed.Anchor.X), FMath::RoundToInt32(Placed.Anchor.Y), FMath::RoundToInt32(Placed.Anchor.Z)));
	Out.Sort([](const FIntVector& A, const FIntVector& B) { return A.X != B.X ? A.X < B.X : A.Y != B.Y ? A.Y < B.Y : A.Z < B.Z; });
	return Out;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityAttachmentPlacementTest, "PCGPlugins.CSRoadNet.City.Attachment.Placement",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityAttachmentPlacementTest::RunTest(const FString& Parameters)
{
	UCSCityAttachmentProfile* Piece = FacadeAttachTests_Piece(TEXT("Sign_Board_W300"), TEXT("Sign"), 380.0f, 150.0f, 250.0f);
	if (!TestNotNull(TEXT("a prop's profile"), Piece)) return false;
	FString Error;
	TestTrue(TEXT("preferred height and spread"), Piece->ValidateData(Error));
	Piece->Placement.HeightSpread = -1.0f;
	TestFalse(TEXT("negative spread"), Piece->ValidateData(Error));
	Piece->Placement.HeightSpread = 150.0f;
	Piece->Placement.MaxHeight = 200.0f;
	TestFalse(TEXT("highest under lowest"), Piece->ValidateData(Error));
	Piece->Placement.MaxHeight = 0.0f;
	Piece->Placement.Support = Piece;
	TestFalse(TEXT("its own support"), Piece->ValidateData(Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeAttachmentsTest, "PCGPlugins.CSRoadNet.City.FacadeAttachments",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityFacadeAttachmentsTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UCSCityFacadeKit* Kit = FacadeAttachTests_Kit(TEXT("DA_NCSimple_Concrete"), 0.3f);
	if (!TestNotNull(TEXT("the Night City kit and props (MakeNCSimpleModules.py, MakeNCSimpleAttachmentAssets.py)"), Kit)) return false;
	FFacadeKitShape Shape = KitShape(*Kit);
	TArray<FString> Problems;
	AttachKit(*Kit, Shape, &Problems);
	for (const FString& Problem : Problems) AddInfo(Problem);
	TestTrue(TEXT("the pieces go on"), Shape.Attach.IsOn() && Shape.Attach.PiecesU.Num() == 3 && Problems.Num() == 0);
	TestEqual(TEXT("bracket, unit and two signs: four meshes"), Shape.Attach.Meshes.Num(), 4);

	// A tall box, 6 x 3 bays and 14 storeys.
	FFacadeBuilding Building;
	Building.Block.Width = 1800.0;
	Building.Block.Depth = 900.0;
	Building.Block.Height = 450.0 + 13.0 * 400.0;
	Building.Shape = ECSCityMassShape::Box;
	Building.Stack = ECSCityMassStack::None;
	Building.Seed = 12345u;
	const FFacadeLayout Layout = LayoutFacade(Shape, Building);
	AddInfo(FString::Printf(TEXT("%d pieces kept of %u that fitted"), Layout.Attachments.Num(), Layout.AttachCandidates));
	TestTrue(TEXT("pieces kept"), Layout.Attachments.Num() >= 10);
	TestTrue(TEXT("some that fitted met a kept one"), uint32(Layout.Attachments.Num()) < Layout.AttachCandidates);
	TestEqual(TEXT("no two boxes meet"), FacadeAttachTests_Meeting(Layout), 0);

	// Each on a wall: its anchor on the box's outline, or on a corner pillar's face standing out of it (the kit places its corners by
	// their origin, bPlacedByOrigin: the pillar stands as far out as its mesh reaches past it), and facing out; none under its lowest;
	// signs mostly low, units high up as much as low down.
	const double PillarOut = Shape.bPlacedByOrigin ? FMath::Max(Shape.Bounds[int32(EFacadeSlot::Corner)].Max.Y, 0.0) : 0.0;
	auto OnLine = [PillarOut](double V, double Line) { return FMath::IsNearlyEqual(V, Line, 1.0) || (PillarOut > 0.0 && FMath::IsNearlyEqual(V, Line + FMath::Sign(Line) * PillarOut, 1.0)); };
	int32 OffWall = 0;
	int32 OnPillars = 0;
	int32 TooLow = 0;
	int32 Signs = 0;
	int32 LowSigns = 0;
	int32 Units = 0;
	int32 HighUnits = 0;
	uint32 Parts = 0;
	for (const FFacadeAttachmentPlaced& Placed : Layout.Attachments)
	{
		const FVector& P = Placed.Anchor;
		const bool bFront = OnLine(P.Y, 450.0) && Placed.Out.Y > 0.99;
		const bool bBack = OnLine(P.Y, -450.0) && Placed.Out.Y < -0.99;
		const bool bRight = OnLine(P.X, 900.0) && Placed.Out.X > 0.99;
		const bool bLeft = OnLine(P.X, -900.0) && Placed.Out.X < -0.99;
		OffWall += bFront || bBack || bRight || bLeft ? 0 : 1;
		OnPillars += FMath::Abs(P.Y) > 450.0 + 1.0 || FMath::Abs(P.X) > 900.0 + 1.0 ? 1 : 0;
		TooLow += P.Z < 250.0 - 0.5 ? 1 : 0;
		const bool bUnit = Placed.Entry == 0;
		Units += bUnit ? 1 : 0;
		HighUnits += bUnit && P.Z > 1500.0 ? 1 : 0;
		Signs += bUnit ? 0 : 1;
		LowSigns += !bUnit && P.Z < 900.0 ? 1 : 0;
		Parts += bUnit ? 2u : 1u;
	}
	AddInfo(FString::Printf(TEXT("units %d (%d above 15 m), signs %d (%d below 9 m), %d on the corner pillars %.0f cm out"), Units, HighUnits, Signs, LowSigns, OnPillars, PillarOut));
	TestEqual(TEXT("each on a wall, facing out"), OffWall, 0);
	TestEqual(TEXT("none under its lowest"), TooLow, 0);
	TestTrue(TEXT("signs: most of them low"), Signs > 0 && LowSigns * 10 >= Signs * 8);
	TestTrue(TEXT("units: at any height, high up too"), Units > 0 && HighUnits * 2 >= Units);
	uint32 Written = 0;
	for (const uint32 Count : Layout.AttachWritten) Written += Count;
	TestEqual(TEXT("each kept piece's parts written (a unit is two)"), Written, Parts);

	// The same building: the same pieces, whatever order the GPU found them in.
	TestTrue(TEXT("the same again"), FacadeAttachTests_Anchors(LayoutFacade(Shape, Building)) == FacadeAttachTests_Anchors(Layout));
	// Without attachments the modules are what they were.
	FFacadeKitShape Plain = Shape;
	Plain.Attach = FFacadeAttachKit();
	const FFacadeLayout Bare = LayoutFacade(Plain, Building);
	TestEqual(TEXT("without: the same modules"), Bare.Modules(), Layout.Modules());
	TestEqual(TEXT("without: none"), Bare.Attachments.Num(), 0);

	// Round corners (R300, solid: the kit's own has a curved window and too little wall round it for these pieces): the curved
	// region takes pieces narrow enough for it, none meeting another.
	UCSCityFacadeKit* RoundKit = FacadeAttachTests_Kit(TEXT("DA_NCSimple_Round"), 0.3f);
	UStaticMesh* Solid = LoadObject<UStaticMesh>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/SM_NC_CornerRoundSolid_R300_H400.SM_NC_CornerRoundSolid_R300_H400"));
	if (!TestTrue(TEXT("the round kit and its solid corner"), RoundKit && Solid)) return false;
	RoundKit->Corner.Mesh = Solid;
	// 12 m deep: on 9 m its corners, a bay each, would leave the sides a bay of wall, and the box would take the plain corner instead
	// (CityEditGpu wave 12 W2).
	FFacadeBuilding Rounded = Building;
	Rounded.Block.Depth = 1200.0;
	const FFacadeLayout Round = LayoutFacade(KitShape(*RoundKit), Rounded);
	TestEqual(TEXT("round: its own corners"), Round.Massing.CornerFallback, int32(INDEX_NONE));
	int32 OnCorners = 0;
	for (const FFacadeAttachmentPlaced& Placed : Round.Attachments) OnCorners += FMath::Abs(Placed.Out.X) < 0.99 && FMath::Abs(Placed.Out.Y) < 0.99 ? 1 : 0;
	AddInfo(FString::Printf(TEXT("round: %d pieces, %d on the corners"), Round.Attachments.Num(), OnCorners));
	TestTrue(TEXT("round: pieces on the corners"), OnCorners > 0);
	TestEqual(TEXT("round: no two boxes meet"), FacadeAttachTests_Meeting(Round), 0);

	// An L: nothing runs into the other wing at the inner corner.
	FFacadeBuilding L = Building;
	L.Block.Depth = 1500.0;
	L.Shape = ECSCityMassShape::L;
	const FFacadeLayout Wings = LayoutFacade(Shape, L);
	TestTrue(TEXT("L: an L with pieces kept"), Wings.Massing.Shape == ECSCityMassShape::L && Wings.Attachments.Num() > 0);
	TestEqual(TEXT("L: no two boxes meet"), FacadeAttachTests_Meeting(Wings), 0);
	const FFacadeMassing& Mass = Wings.Massing;
	const double CellX = L.Block.Width / FMath::Max(Mass.GridX, 1);
	const double CellY = L.Block.Depth / FMath::Max(Mass.GridY, 1);
	int32 Inside = 0;
	for (const FFacadeAttachmentPlaced& Placed : Wings.Attachments)
	{
		const int32 I = FMath::FloorToInt32((Placed.Centre.X + 0.5 * L.Block.Width) / CellX);
		const int32 J = FMath::FloorToInt32((Placed.Centre.Y + 0.5 * L.Block.Depth) / CellY);
		for (int32 Tier = 0; Tier < Mass.Tiers.Num(); Tier++) Inside += Mass.At(Tier, I, J) && Placed.Centre.Z > Shape.StoreyBase(Mass.Tiers[Tier].First) && Placed.Centre.Z < Shape.StoreyBase(Mass.Tiers[Tier].End) ? 1 : 0;
	}
	TestEqual(TEXT("L: no piece's middle inside the building"), Inside, 0);
	return true;
}

// A kit's tables worked out once and kept (CityEditGpu A5, CSCityFacade.h): asked again, the same tables, and what KitShape works out there
// and then; worked out again, to what KitShape works out then, when the kit changes in code with no notice, when a piece's data asset is
// edited as the details panel edits it, and when a piece is changed by an undoable edit (Modify first).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityKitTablesTest, "PCGPlugins.CSRoadNet.City.KitTables",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSCityKitTablesTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UCSCityFacadeKit* Kit = FacadeAttachTests_Kit(TEXT("DA_NCSimple_Concrete"), 0.3f);
	if (!TestNotNull(TEXT("the Night City kit and props (MakeNCSimpleModules.py, MakeNCSimpleAttachmentAssets.py)"), Kit)) return false;
	auto Now = [Kit]() { return HashKitShape(*Kit, KitShape(*Kit)); };

	const TSharedRef<const FFacadeKitTables> First = KitTablesNow(*Kit);
	TestTrue(TEXT("kept: the same tables asked again"), &KitTablesNow(*Kit).Get() == &First.Get());
	TestTrue(TEXT("kept: FindKitTables gives them too (a test waits for any load)"), FindKitTables(*Kit).Get() == &First.Get());
	TestEqual(TEXT("kept: KitHash is theirs"), KitHash(*Kit), First->Hash);
	TestEqual(TEXT("kept: the hash of the shape worked out now"), First->Hash, Now());
	TestTrue(TEXT("kept: the pieces go on"), First->Shape.Attach.IsOn() && First->Shape.Attach.PiecesU.Num() == 3);
	int32 WrongMeshes = 0;
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++) WrongMeshes += First->Meshes[Slot] == (First->Shape.bHas[Slot] ? Kit->Module(Slot).Mesh.Get() : nullptr) ? 0 : 1;
	for (int32 Mesh = 0; Mesh < First->Shape.Attach.Meshes.Num(); Mesh++) WrongMeshes += First->Meshes[FacadeSlots + Mesh] == First->Shape.Attach.Meshes[Mesh] ? 0 : 1;
	TestEqual(TEXT("kept: each slot's mesh, the attachments' after the modules'"), WrongMeshes, 0);
	TArray<TSharedRef<const FFacadeKitTables>> Banks;
	const UCSCityFacadeKit* Styles[] = { nullptr, Kit };
	TestTrue(TEXT("banks: ready"), FindKitBanks(*Kit, Styles, Banks));
	TestTrue(TEXT("banks: the kit's, then a null style's and the same kit's are the kit's"), Banks.Num() == 3 && &Banks[0].Get() == &First.Get() && &Banks[1].Get() == &First.Get() && &Banks[2].Get() == &First.Get());

	// Changed in code, nobody told: the kit's own fields are part of the key.
	Kit->WindowChance = Kit->WindowChance > 0.5f ? Kit->WindowChance - 0.25f : Kit->WindowChance + 0.25f;
	const TSharedRef<const FFacadeKitTables> Edited = KitTablesNow(*Kit);
	TestTrue(TEXT("kit changed: worked out again"), &Edited.Get() != &First.Get());
	TestTrue(TEXT("kit changed: another hash, the one worked out now"), Edited->Hash != First->Hash && Edited->Hash == Now());

	// A piece's data asset edited as the details panel edits it.
	UCSCityAttachmentProfile* Unit = Kit->Attachments[0].Piece;
	if (!TestNotNull(TEXT("the unit"), Unit)) return false;
	Unit->Placement.PreferredHeight += 120.0f;
	FProperty* Placement = FindFProperty<FProperty>(UCSCityAttachmentProfile::StaticClass(), GET_MEMBER_NAME_CHECKED(UCSCityAttachmentProfile, Placement));
	FPropertyChangedEvent Event(Placement);
	Unit->PostEditChangeProperty(Event);
	const TSharedRef<const FFacadeKitTables> Told = KitTablesNow(*Kit);
	TestTrue(TEXT("piece edited: worked out again"), &Told.Get() != &Edited.Get());
	TestTrue(TEXT("piece edited: another hash, the one worked out now"), Told->Hash != Edited->Hash && Told->Hash == Now());

	// A piece changed by an undoable edit: Modify, then the change.
	Unit->Modify();
	Unit->Placement.Clearance += 15.0f;
	const TSharedRef<const FFacadeKitTables> Modified = KitTablesNow(*Kit);
	TestTrue(TEXT("piece modified: worked out again"), &Modified.Get() != &Told.Get());
	TestTrue(TEXT("piece modified: another hash, the one worked out now"), Modified->Hash != Told->Hash && Modified->Hash == Now());

	// What CheckAttachments finds is what AttachKit finds.
	TArray<FString> Problems;
	AttachKit(*Kit, KitShape(*Kit, /*bAttachments*/ false), &Problems);
	TestTrue(TEXT("check: AttachKit's problems"), Kit->CheckAttachments() == Problems);
	return true;
}

#endif
