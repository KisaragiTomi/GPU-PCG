#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityAttachmentProfile.h"
#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include "UObject/Package.h"

namespace
{
// The pipes' four pieces as Scripts/NightCity/MakeNCPipes.py makes them (a pipe 100 across), on a kit's shape, with the odds given.
void CSCityPipeTests_On(CSCity::FFacadeKitShape& Kit, float Chance, float Branch, float Full, float Base)
{
	using CSCity::FacadePipeSlot;
	for (int32 Piece = 0; Piece < 4; Piece++) Kit.bHas[FacadePipeSlot + Piece] = true;
	Kit.Bounds[FacadePipeSlot + 0] = FBox(FVector(-50.0, -50.0, 0.0), FVector(50.0, 50.0, 100.0));
	Kit.Bounds[FacadePipeSlot + 1] = FBox(FVector(-56.0, -56.0, 0.0), FVector(100.0, 56.0, 156.0));
	Kit.Bounds[FacadePipeSlot + 2] = FBox(FVector(-56.0, -56.0, -60.0), FVector(60.0, 56.0, 60.0));
	Kit.Bounds[FacadePipeSlot + 3] = FBox(FVector(-57.0, -80.0, -15.0), FVector(57.0, 57.0, 15.0));
	Kit.PipeChance = Chance;
	Kit.PipeBranchChance = Branch;
	Kit.PipeFullHeightChance = Full;
	Kit.PipeFromBaseChance = Base;
	Kit.PipeDiameter = 26.0;
	Kit.PipeThinDiameter = 15.0;
	Kit.PipeCompanions = 2;
	Kit.PipeBranchHeight = 40.0;
	Kit.PipeBranchBays = 2;
	Kit.PipeBracketEvery = 200.0;
}

// A plain box's kit: walls and windows in whole columns, shop fronts and a door on the ground storey, a parapet.
CSCity::FFacadeKitShape CSCityPipeTests_Kit()
{
	using CSCity::EFacadeSlot;
	CSCity::FFacadeKitShape Kit;
	for (int32 Slot = 0; Slot <= int32(EFacadeSlot::GroundWindow); Slot++) Kit.bHas[Slot] = true;
	Kit.Bay = 300.0;
	Kit.Storey = 400.0;
	Kit.Ground = 450.0;
	Kit.Parapet = 110.0;
	Kit.WindowChance = 0.5;
	Kit.SideWindowChance = 0.5;
	Kit.BackWindowChance = 0.5;
	Kit.GroundWindowChance = 0.5;
	for (const EFacadeSlot Slot : { EFacadeSlot::Wall, EFacadeSlot::Window, EFacadeSlot::Door, EFacadeSlot::GroundWall, EFacadeSlot::GroundWindow }) Kit.Bounds[int32(Slot)] = FBox(FVector(0.0, -50.0, 0.0), FVector(300.0, 0.0, 400.0));
	Kit.Bounds[int32(EFacadeSlot::Parapet)] = FBox(FVector(0.0, -40.0, 0.0), FVector(300.0, 0.0, 110.0));
	Kit.Bounds[int32(EFacadeSlot::Roof)] = FBox(FVector(0.0, 0.0, -20.0), FVector(300.0, 300.0, 0.0));
	Kit.Bounds[int32(EFacadeSlot::CornerInner)] = FBox(FVector(0.0, 0.0, 0.0), FVector(100.0, 100.0, 400.0));
	Kit.Bounds[int32(EFacadeSlot::Corner)] = FBox(FVector(0.0, -40.0, 0.0), FVector(40.0, 0.0, 400.0));
	return Kit;
}

uint32 CSCityPipeTests_Pieces(const CSCity::FFacadeLayout& Out)
{
	uint32 Sum = 0;
	for (int32 Piece = 0; Piece < 4; Piece++) Sum += Out.Counts[CSCity::FacadePipeSlot + Piece];
	return Sum;
}

bool CSCityPipeTests_Overlap(const FBox& A, const FBox& B, double Slack)
{
	return A.Min.X < B.Max.X - Slack && B.Min.X < A.Max.X - Slack && A.Min.Y < B.Max.Y - Slack && B.Min.Y < A.Max.Y - Slack && A.Min.Z < B.Max.Z - Slack && B.Min.Z < A.Max.Z - Slack;
}

// Along which side of a W x D footprint (building frame, from its middle) a box outside it stands: 0 front (+Y), 1 right (+X), 2 back,
// 3 left; -1 inside or past a corner.
int32 CSCityPipeTests_Side(const FBox& Box, double Width, double Depth)
{
	const bool bAlongX = Box.Max.X > -0.5 * Width && Box.Min.X < 0.5 * Width;
	const bool bAlongY = Box.Max.Y > -0.5 * Depth && Box.Min.Y < 0.5 * Depth;
	if (bAlongX && Box.Min.Y >= 0.5 * Depth - 0.5) return 0;
	if (bAlongY && Box.Min.X >= 0.5 * Width - 0.5) return 1;
	if (bAlongX && Box.Max.Y <= -0.5 * Depth + 0.5) return 2;
	if (bAlongY && Box.Max.X <= -0.5 * Width + 0.5) return 3;
	return -1;
}

// The wall a module of a W x D footprint's walls stands in (its middle within 60 cm inside a side), -1 none.
int32 CSCityPipeTests_CellSide(const FBox& Cell, double Width, double Depth)
{
	const FVector Middle = Cell.GetCenter();
	if (Middle.Y > 0.5 * Depth - 60.0) return 0;
	if (Middle.X > 0.5 * Width - 60.0) return 1;
	if (Middle.Y < -0.5 * Depth + 60.0) return 2;
	if (Middle.X < -0.5 * Width + 60.0) return 3;
	return -1;
}

// A box's stretch along its side's wall.
FVector2D CSCityPipeTests_Along(const FBox& Box, int32 Side)
{
	return (Side & 1) == 0 ? FVector2D(Box.Min.X, Box.Max.X) : FVector2D(Box.Min.Y, Box.Max.Y);
}

// Upright straight runs: taller than they are wide, a metre at least.
bool CSCityPipeTests_Upright(const FBox& Box)
{
	const FVector Size = Box.GetSize();
	return Size.Z >= 100.0 && Size.Z > 2.0 * FMath::Max(Size.X, Size.Y);
}

// A Night City prop's profile (Scripts/NightCity/MakeNCSimpleAttachmentAssets.py) copied, its placement set here.
UCSCityAttachmentProfile* CSCityPipeTests_Piece(const TCHAR* Name, FName Category, float Preferred, float Spread, float Lowest, UCSCityAttachmentProfile* Support = nullptr)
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

// A kept attachment's box in the building's frame, as an axis-aligned box round it.
FBox CSCityPipeTests_PlacedBox(const CSCity::FFacadeAttachmentPlaced& Placed)
{
	const FVector2D X = -FVector2D(Placed.Out).GetSafeNormal();
	const FVector2D Y(-X.Y, X.X);
	const FVector Half(FMath::Abs(X.X) * Placed.Half.X + FMath::Abs(Y.X) * Placed.Half.Y, FMath::Abs(X.Y) * Placed.Half.X + FMath::Abs(Y.Y) * Placed.Half.Y, Placed.Half.Z);
	return FBox(Placed.Centre - Half, Placed.Centre + Half);
}
}

// Pipes up the walls (FCSCityFacadePipes): none without the pieces or the odds; with every wall's odds at 1, a system on each wall,
// standing off it, never over a window column nor across a shop front or the door, its branches a storey apart at their height over
// each floor, brackets on every run, the full height ones turning over the parapet; the same again for the same building.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityPipesTest, "PCGPlugins.CSRoadNet.City.Pipes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityPipesTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	FFacadeKitShape Kit = CSCityPipeTests_Kit();
	// 18 x 12 m, the ground storey and three more, its door in the front.
	FFacadeBuilding Building;
	// Front +Y: the building's frame is the world's, so that a neighbour can be put beside it in the world.
	Building.Block.Front = FVector2D(0.0, 1.0);
	Building.Block.Width = 1800.0;
	Building.Block.Depth = 1200.0;
	Building.Block.Height = 450.0 + 3.0 * 400.0;
	Building.Seed = 31u;
	Building.Shape = ECSCityMassShape::Box;
	Building.Stack = ECSCityMassStack::None;
	const double Top = Building.Block.Height;

	TestEqual(TEXT("no pieces: no pipes"), CSCityPipeTests_Pieces(LayoutFacade(Kit, Building)), 0u);
	CSCityPipeTests_On(Kit, 0.0f, 1.0f, 1.0f, 1.0f);
	TestEqual(TEXT("no odds: no pipes"), CSCityPipeTests_Pieces(LayoutFacade(Kit, Building)), 0u);
	FFacadeKitShape NoTee = Kit;
	CSCityPipeTests_On(NoTee, 1.0f, 1.0f, 1.0f, 1.0f);
	NoTee.bHas[FacadePipeSlot + int32(EFacadePipePiece::Tee)] = false;
	TestEqual(TEXT("a piece missing: no pipes"), CSCityPipeTests_Pieces(LayoutFacade(NoTee, Building)), 0u);

	CSCityPipeTests_On(Kit, 1.0f, 1.0f, 1.0f, 1.0f);
	const FFacadeLayout Out = LayoutFacade(Kit, Building);
	const TArray<FBox>& Straights = Out.Boxes[FacadePipeSlot + int32(EFacadePipePiece::Straight)];
	const TArray<FBox>& Elbows = Out.Boxes[FacadePipeSlot + int32(EFacadePipePiece::Elbow)];
	const TArray<FBox>& Tees = Out.Boxes[FacadePipeSlot + int32(EFacadePipePiece::Tee)];
	const TArray<FBox>& Brackets = Out.Boxes[FacadePipeSlot + int32(EFacadePipePiece::Bracket)];
	AddInfo(FString::Printf(TEXT("straights %d, elbows %d, tees %d, brackets %d"), Straights.Num(), Elbows.Num(), Tees.Num(), Brackets.Num()));

	// The upright runs: on every side, off the wall; none over a window column; none across a shop front or the door low down.
	const FBox Footprint(FVector(-0.5 * Building.Block.Width, -0.5 * Building.Block.Depth, 0.0), FVector(0.5 * Building.Block.Width, 0.5 * Building.Block.Depth, Top));
	TSet<int32> Sides;
	int32 Upright = 0;
	int32 Inside = 0;
	int32 OverWindows = 0;
	int32 OverShops = 0;
	for (const FBox& Run : Straights)
	{
		if (!CSCityPipeTests_Upright(Run)) continue;
		Upright++;
		Inside += CSCityPipeTests_Overlap(Run, Footprint, 1.0) ? 1 : 0;
		const int32 Side = CSCityPipeTests_Side(Run, Building.Block.Width, Building.Block.Depth);
		if (Side < 0) continue;
		Sides.Add(Side);
		const FVector2D Along = CSCityPipeTests_Along(Run, Side);
		auto Crosses = [&](EFacadeSlot Slot)
		{
			int32 Hits = 0;
			for (const FBox& Cell : Out.Boxes[int32(Slot)])
			{
				const FVector2D CellAlong = CSCityPipeTests_Along(Cell, Side);
				const bool bSameWall = CSCityPipeTests_CellSide(Cell, Building.Block.Width, Building.Block.Depth) == Side;
				if (bSameWall && Along.X < CellAlong.Y - 1.0 && CellAlong.X < Along.Y - 1.0 && Run.Min.Z < Cell.Max.Z - 1.0 && Cell.Min.Z < Run.Max.Z - 1.0) Hits++;
			}
			return Hits;
		};
		OverWindows += Crosses(EFacadeSlot::Window);
		OverShops += Crosses(EFacadeSlot::GroundWindow) + Crosses(EFacadeSlot::Door);
	}
	TestTrue(TEXT("upright runs on all four sides"), Sides.Num() == 4 && Upright >= 4);
	TestEqual(TEXT("off the wall, none inside the building's box"), Inside, 0);
	TestEqual(TEXT("none over a window"), OverWindows, 0);
	TestEqual(TEXT("none across a shop front or the door"), OverShops, 0);

	// Branches: a tee at a branch's height over a floor of the storeys above the ground one, each with its level run.
	int32 Level = 0;
	for (const FBox& Run : Straights)
	{
		const FVector Size = Run.GetSize();
		Level += FMath::Max(Size.X, Size.Y) > 2.0 * Size.Z ? 1 : 0;
	}
	int32 OffHeight = 0;
	for (const FBox& Tee : Tees)
	{
		const double Z = Tee.GetCenter().Z;
		bool bAt = false;
		for (const double Floor : { 450.0, 850.0, 1250.0 }) bAt |= FMath::IsNearlyEqual(Z, Floor + 40.0, 1.0);
		OffHeight += bAt ? 0 : 1;
	}
	TestTrue(TEXT("branches"), Tees.Num() > 0);
	TestEqual(TEXT("each branch at its height over an upper floor"), OffHeight, 0);
	TestTrue(TEXT("each branch a level run"), Level >= Tees.Num());
	TestTrue(TEXT("brackets on every run"), Brackets.Num() >= Upright + Tees.Num());
	// The full height ones turn over the parapet.
	double Highest = TNumericLimits<double>::Lowest();
	for (const FBox& Box : Elbows) Highest = FMath::Max(Highest, Box.Max.Z);
	TestTrue(TEXT("over the parapet"), Highest > Top + 110.0);
	// A cornice standing out of the wall past the pipes' backs (placed by its origin, UCSCityFacadeKit::bPlacedByOrigin): none turns
	// over it, the full height ones end under it. One standing out less than their backs lets them over still.
	auto HighestElbow = [&Building](const FFacadeKitShape& With)
	{
		double Z = TNumericLimits<double>::Lowest();
		for (const FBox& Box : LayoutFacade(With, Building).Boxes[FacadePipeSlot + int32(EFacadePipePiece::Elbow)]) Z = FMath::Max(Z, Box.Max.Z);
		return Z;
	};
	FFacadeKitShape Cornice = Kit;
	Cornice.bPlacedByOrigin = true;
	Cornice.Bounds[int32(EFacadeSlot::Parapet)] = FBox(FVector(0.0, -40.0, 0.0), FVector(300.0, 40.0, 110.0));
	const double UnderCornice = HighestElbow(Cornice);
	TestTrue(TEXT("a cornice standing out: none over it"), UnderCornice > 0.0 && UnderCornice < Top);
	Cornice.Bounds[int32(EFacadeSlot::Parapet)] = FBox(FVector(0.0, -40.0, 0.0), FVector(300.0, 4.0, 110.0));
	TestTrue(TEXT("a parapet standing out less than the pipes' backs: over it"), HighestElbow(Cornice) > Top + 110.0);

	// The same building: the same pipes.
	const FFacadeLayout Again = LayoutFacade(Kit, Building);
	bool bSame = true;
	for (int32 Piece = 0; Piece < 4; Piece++) bSame &= Again.Counts[FacadePipeSlot + Piece] == Out.Counts[FacadePipeSlot + Piece];
	TestTrue(TEXT("the same again"), bSame);
	// Its walls are what they were without pipes.
	FFacadeKitShape Plain = Kit;
	Plain.PipeChance = 0.0f;
	TestEqual(TEXT("the modules as without"), LayoutFacade(Plain, Building).Modules() + CSCityPipeTests_Pieces(Out), Out.Modules());

	// A taller neighbour against its right side (a party wall): no pipe of either goes into the other. The neighbour covers that
	// side all the way up, so it has none; the neighbour's left side has them only over its roof.
	FFacadeBuilding Tall = Building;
	Tall.Block.Base = FVector(0.5 * Building.Block.Width + 600.0, 0.0, 0.0);
	Tall.Block.Width = 1200.0;
	Tall.Block.Height = 450.0 + 7.0 * 400.0;
	Tall.Seed = 77u;
	const FFacadeLayout Pair = LayoutFacade(Kit, Building, nullptr, 0, 0, MakeArrayView(&Tall, 1));
	// The upright runs standing off the shared wall (x = Shared), away from its ends: off the low one's side they would stand inside
	// the neighbour (none at all); off the neighbour's, over the low one (only above its roof and parapet).
	const double Shared = 0.5 * Building.Block.Width;
	int32 IntoTall = 0;
	int32 IntoLow = 0;
	int32 OverLow = 0;
	for (const FBox& Run : Pair.Boxes[FacadePipeSlot + int32(EFacadePipePiece::Straight)])
	{
		if (!CSCityPipeTests_Upright(Run) || Run.Min.Y < -0.5 * Building.Block.Depth + 5.0 || Run.Max.Y > 0.5 * Building.Block.Depth - 5.0) continue;
		const double X = Run.GetCenter().X;
		if (X > Shared && X < Shared + 40.0 && Run.Min.Z < Top + 110.0) IntoTall++;
		if (X < Shared && X > Shared - 40.0)
		{
			if (Run.Min.Z < Top - 5.0) IntoLow++;
			else if (Run.Min.Z > Top + 110.0) OverLow++;
		}
	}
	AddInfo(FString::Printf(TEXT("party wall: %d runs off it into the tall one, %d into the low one, %d over the low one's roof"), IntoTall, IntoLow, OverLow));
	const uint32 Alone = CSCityPipeTests_Pieces(LayoutFacade(Kit, Building)) + CSCityPipeTests_Pieces(LayoutFacade(Kit, Tall));
	AddInfo(FString::Printf(TEXT("pipe pieces: %u each alone, %u side by side"), Alone, CSCityPipeTests_Pieces(Pair)));
	TestTrue(TEXT("side by side, fewer pipes"), CSCityPipeTests_Pieces(Pair) < Alone);
	TestEqual(TEXT("none off the covered party wall into the neighbour"), IntoTall, 0);
	TestEqual(TEXT("the neighbour's none down into the low one"), IntoLow, 0);
	TestTrue(TEXT("the neighbour's over the low one's roof"), OverLow > 0);
	return true;
}

// The attachments keep out of the pipes, which go on first: a Night City kit with air conditioners and signs (as City.FacadeAttachments)
// and a system on every wall; no kept piece's box meets a pipe's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityPipesAttachmentsTest, "PCGPlugins.CSRoadNet.City.PipesAttachments",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityPipesAttachmentsTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	UCSCityFacadeKit* Source = LoadObject<UCSCityFacadeKit>(nullptr, TEXT("/PCGPlugins/CSRoadNet/Houses/NCSimple/DA_NCSimple_Concrete.DA_NCSimple_Concrete"));
	UCSCityAttachmentProfile* Bracket = CSCityPipeTests_Piece(TEXT("AC_Bracket_W88"), NAME_None, 0.0f, 0.0f, 0.0f);
	UCSCityAttachmentProfile* Unit = CSCityPipeTests_Piece(TEXT("AC_D_W83"), TEXT("AirConditioner"), 0.0f, 0.0f, 250.0f, Bracket);
	UCSCityAttachmentProfile* Board = CSCityPipeTests_Piece(TEXT("Sign_Board_W300"), TEXT("Sign"), 380.0f, 150.0f, 250.0f);
	if (!TestTrue(TEXT("the Night City kit and props (MakeNCSimpleModules.py, MakeNCSimpleAttachmentAssets.py)"), Source && Bracket && Unit && Board)) return false;
	UCSCityFacadeKit* Kit = DuplicateObject<UCSCityFacadeKit>(Source, GetTransientPackage());
	Kit->Attachments.Reset();
	for (const TPair<UCSCityAttachmentProfile*, float>& Entry : { TPair<UCSCityAttachmentProfile*, float>(Unit, 2.0f), TPair<UCSCityAttachmentProfile*, float>(Board, 1.0f) })
	{
		FCSCityFacadeAttachment& Attachment = Kit->Attachments.AddDefaulted_GetRef();
		Attachment.Piece = Entry.Key;
		Attachment.Weight = Entry.Value;
	}
	Kit->AttachmentDensity = 0.6f;
	Kit->Pipes = FCSCityFacadePipes();
	FFacadeKitShape Shape = KitShape(*Kit);
	CSCityPipeTests_On(Shape, 1.0f, 1.0f, 1.0f, 1.0f);

	FFacadeBuilding Building;
	Building.Block.Width = 1800.0;
	Building.Block.Depth = 900.0;
	Building.Block.Height = 450.0 + 7.0 * 400.0;
	Building.Shape = ECSCityMassShape::Box;
	Building.Stack = ECSCityMassStack::None;
	Building.Seed = 12345u;
	const FFacadeLayout Out = LayoutFacade(Shape, Building);
	TArray<FBox> Pipes;
	for (int32 Piece = 0; Piece < 4; Piece++) Pipes.Append(Out.Boxes[FacadePipeSlot + Piece]);
	int32 Meeting = 0;
	for (const FFacadeAttachmentPlaced& Placed : Out.Attachments)
	{
		const FBox Box = CSCityPipeTests_PlacedBox(Placed);
		for (const FBox& Pipe : Pipes) Meeting += CSCityPipeTests_Overlap(Box, Pipe, 1.0) ? 1 : 0;
	}
	AddInfo(FString::Printf(TEXT("%d pipe pieces, %d attachments kept"), Pipes.Num(), Out.Attachments.Num()));
	TestTrue(TEXT("pipes and attachments both"), Pipes.Num() > 0 && Out.Attachments.Num() > 0);
	TestEqual(TEXT("no attachment meets a pipe"), Meeting, 0);
	// Without the pipes, pieces stand where they were.
	FFacadeKitShape Plain = Shape;
	Plain.PipeChance = 0.0f;
	const FFacadeLayout Bare = LayoutFacade(Plain, Building);
	int32 BareMeeting = 0;
	for (const FFacadeAttachmentPlaced& Placed : Bare.Attachments)
	{
		const FBox Box = CSCityPipeTests_PlacedBox(Placed);
		for (const FBox& Pipe : Pipes) BareMeeting += CSCityPipeTests_Overlap(Box, Pipe, 1.0) ? 1 : 0;
	}
	AddInfo(FString::Printf(TEXT("without pipes %d attachments, %d of them where the pipes would be"), Bare.Attachments.Num(), BareMeeting));
	TestTrue(TEXT("without pipes, some pieces stand where they would be"), BareMeeting > 0);
	return true;
}

// The placeable surfaces' cover goes by the other buildings' own massing, not their boxes: beside a neighbour whose tower stands in
// from its podium's sides, the low building's party wall is open over the podium's roof, and pipes go there; none goes into what the
// neighbour holds. Several low buildings (seeds), each beside the same neighbour.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityPipesCoverTest, "PCGPlugins.CSRoadNet.City.PipesCover",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityPipesCoverTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	FFacadeKitShape Kit = CSCityPipeTests_Kit();
	CSCityPipeTests_On(Kit, 1.0f, 1.0f, 1.0f, 1.0f);
	FFacadeBuilding Low;
	Low.Block.Front = FVector2D(0.0, 1.0);
	Low.Block.Width = 1800.0;
	Low.Block.Depth = 1200.0;
	Low.Block.Height = 450.0 + 5.0 * 400.0;
	Low.Shape = ECSCityMassShape::Box;
	Low.Stack = ECSCityMassStack::None;
	// To its right, as deep, three storeys higher: a podium of one to three storeys and a tower on it, which six bays wide always stands
	// at least a bay in from the podium's sides (CSCityFacade.usf, STACK_PODIUM: centred, 45-70% of the width).
	FFacadeBuilding Step = Low;
	Step.Block.Base = FVector(0.5 * Low.Block.Width + 900.0, 0.0, 0.0);
	Step.Block.Width = 1800.0;
	Step.Block.Height = 450.0 + 8.0 * 400.0;
	Step.Seed = 4242u;
	Step.Stack = ECSCityMassStack::PodiumTower;
	Step.bLockMassing = true;
	const FFacadeMassing Mass = LayoutFacade(Kit, Step).Massing;
	bool bInset = Mass.Tiers.Num() >= 2 && Mass.GridX == 6 && Mass.GridY > 0;
	for (int32 J = 0; bInset && J < Mass.GridY; J++) bInset = !Mass.At(1, 0, J);
	if (!TestTrue(TEXT("the neighbour: a podium, and a tower in from its side against the low building"), bInset)) return false;
	// What it holds, cell by cell and tier by tier, in the low building's frame: from under its base (the shader's metre) or its
	// tier's floor up to its parapet's top (110).
	const double CellX = Step.Block.Width / Mass.GridX;
	const double CellY = Step.Block.Depth / Mass.GridY;
	auto StoreyBase = [&Kit](int32 S) { return Kit.StoreyBase(S); };
	TArray<FBox> Held;
	for (int32 T = 0; T < Mass.Tiers.Num(); T++)
	{
		for (int32 J = 0; J < Mass.GridY; J++)
		{
			for (int32 I = 0; I < Mass.GridX; I++)
			{
				if (!Mass.At(T, I, J)) continue;
				const double X0 = Step.Block.Base.X - 0.5 * Step.Block.Width + I * CellX;
				const double Y0 = Step.Block.Base.Y - 0.5 * Step.Block.Depth + J * CellY;
				Held.Add(FBox(FVector(X0, Y0, T == 0 ? -100.0 : StoreyBase(Mass.Tiers[T].First)), FVector(X0 + CellX, Y0 + CellY, StoreyBase(Mass.Tiers[T].End) + 110.0)));
			}
		}
	}
	const double Shared = 0.5 * Low.Block.Width;
	const double Lower = StoreyBase(Mass.Tiers[0].End) + 110.0;
	int32 Into = 0;
	int32 OverTerrace = 0;
	for (uint32 Seed = 1u; Seed <= 12u; Seed++)
	{
		Low.Seed = Seed * 7919u;
		const FFacadeLayout Pair = LayoutFacade(Kit, Low, nullptr, 0, 0, MakeArrayView(&Step, 1));
		for (const FBox& Run : Pair.Boxes[FacadePipeSlot + int32(EFacadePipePiece::Straight)])
		{
			// The low building's runs off its right side, the shared wall.
			const double X = Run.GetCenter().X;
			if (!CSCityPipeTests_Upright(Run) || X <= Shared || X >= Shared + 40.0 || Run.Max.Y > 0.5 * Low.Block.Depth || Run.Min.Y < -0.5 * Low.Block.Depth) continue;
			for (const FBox& Cell : Held) Into += CSCityPipeTests_Overlap(Run, Cell, 1.0) ? 1 : 0;
			// Over the podium: higher than it, lower than the neighbour's top (where its box would have kept them out).
			OverTerrace += Run.Max.Z > Lower + 50.0 && Run.Min.Z < Step.Block.Height ? 1 : 0;
		}
	}
	AddInfo(FString::Printf(TEXT("neighbour: %d tiers, its podium to %.0f; party wall runs: %d into it, %d over its podium"), Mass.Tiers.Num(), Lower, Into, OverTerrace));
	TestEqual(TEXT("none into what the neighbour holds"), Into, 0);
	TestTrue(TEXT("some over its podium, where its box would have kept them out"), OverTerrace > 0);
	return true;
}

#endif
