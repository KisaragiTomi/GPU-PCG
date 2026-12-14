#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityFacade.h"
#include "CSCityFacadeKit.h"
#include <cmath>

// No wall under two bays besides what its corners take (CityEditGpu wave 12 W and W2, the user's rulings of 12-09 and 12-10; CSCityFacade.usf's
// FACADE_MIN_WALL, MassEat and MassLeastGrid): the prepare pass draws every straight wall of every tier (a footprint's notches and wings, a
// courtyard's inner walls, a setback, a tower, the base under an overhang) two window bays long or more, and besides those the bays the outer
// corners at its two ends take (a corner piece about a bay wide takes one off each wall it ends, about two bays wide two; an inner corner
// none), for every shape and stacking asked for or drawn. The box is given room for that first: more, narrower bays, none under 0.8 of the
// kit's; else the grid as rounded, two bays at least across and deep, and every outer corner of it a style that takes none (the kit's square
// corner, its own, else none at all). That grid and the massing on it are worked out here as the shader has them (FacadeWallTests_Grid,
// FacadeWallTests_Massing), and every building the GPU drew is checked against them. A building W2 leaves alone (round 1's grid, no corner
// taking a bay, no size drawn again) keeps round 1's massing (package W's, worked out by the same port by its rules) bit for bit.

namespace
{
// CSCityFacade.usf's FACADE_MIN_WALL and FACADE_MAX_BAYS.
constexpr int32 FacadeWallTests_MinWall = 2;
constexpr int32 FacadeWallTests_MaxBays = 64;

// The draw as CSCityFacade.usf has it (FacadeHash, FacadeDraw, FacadeDrawRange and FacadePrepareCS's massing), with no field and one kit.
// Each float product and sum is rounded on its own, as the shader's are; where the driver fusing a multiply with the add after it (as it
// may, precise or not) would floor or pick otherwise, the draw is marked too close to call.
uint32 FacadeWallTests_Hash(uint32 X)
{
	X ^= X >> 16;
	X *= 0x7feb352du;
	X ^= X >> 15;
	X *= 0x846ca68bu;
	X ^= X >> 16;
	return X;
}

// A float product or sum rounded to a float on its own: through a volatile, so that no compiler fuses it with what comes next or keeps it
// wider, whatever floating-point model the module is built with (CSRoadNet's is precise; UE's default is fast).
float FacadeWallTests_Mul(float A, float B)
{
	volatile float Out = A * B;
	return Out;
}

float FacadeWallTests_Add(float A, float B)
{
	volatile float Out = A + B;
	return Out;
}

float FacadeWallTests_Draw(uint32 Seed, uint32 Key)
{
	return float(FacadeWallTests_Hash(Seed ^ FacadeWallTests_Hash(Key * 0x9E3779B1u + 0x5BD1E995u)) >> 8) * (1.0f / 16777216.0f);
}

int32 FacadeWallTests_DrawRange(uint32 Seed, uint32 Key, int32 Lo, int32 Hi)
{
	if (Hi <= Lo) return Lo;
	return FMath::Min(Lo + int32(FacadeWallTests_Mul(FacadeWallTests_Draw(Seed, Key), float(Hi - Lo + 1))), Hi);
}

// floor(N * lerp(A, B, Draw) + 0.5), DXC's lerp being A + Draw * (B - A): each multiply and add rounded on its own (what comes back), or
// either multiply fused with its add; bAmbiguous is set where those floor apart.
int32 FacadeWallTests_FloorLerp(int32 N, float A, float B, float Draw, bool& bAmbiguous)
{
	const float Span = FacadeWallTests_Add(B, -A);
	const float Lerps[2] = { FacadeWallTests_Add(A, FacadeWallTests_Mul(Draw, Span)), std::fma(Draw, Span, A) };
	int32 Out = 0;
	for (int32 Way = 0; Way < 4; Way++)
	{
		const float Lerp = Lerps[Way >> 1];
		const float Sum = (Way & 1) != 0 ? std::fma(float(N), Lerp, 0.5f) : FacadeWallTests_Add(FacadeWallTests_Mul(float(N), Lerp), 0.5f);
		const int32 Floor = FMath::FloorToInt32(Sum);
		if (Way == 0) Out = Floor;
		else if (Floor != Out) bAmbiguous = true;
	}
	return Out;
}

// The footprint (ECSCityMassShape's number) drawn by Weights (box, L, U, T, courtyard) among the shapes Fits has: Draw times their total,
// less each weight in turn until it is under the next; a box when it has none. The driver may fuse the first subtraction with the
// multiply: bAmbiguous is set where that picks another.
int32 FacadeWallTests_Pick(const bool (&Fits)[6], const float (&Weights)[5], float Draw, bool& bAmbiguous)
{
	float Total = 0.0f;
	for (int32 K = 0; K < 5; K++) Total = FacadeWallTests_Add(Total, Fits[K + 1] ? Weights[K] : 0.0f);
	int32 Picked[2] = { 1, 1 };
	for (int32 Way = 0; Way < 2 && Total > 0.0f; Way++)
	{
		float Pick = FacadeWallTests_Mul(Draw, Total);
		bool bFirst = true;
		for (int32 K = 0; K < 5; K++)
		{
			if (!Fits[K + 1] || Weights[K] <= 0.0f) continue;
			Picked[Way] = K + 1;
			if (Pick < Weights[K]) break;
			Pick = Way == 1 && bFirst ? std::fma(Draw, Total, -Weights[K]) : FacadeWallTests_Add(Pick, -Weights[K]);
			bFirst = false;
		}
	}
	if (Picked[0] != Picked[1]) bAmbiguous = true;
	return Picked[0];
}

// The count of Units nearest Length, halves up, Lo..Hi (CSCityFacade.usf's FacadeRoundCount: a guess put right by products, exact for
// these sizes).
int32 FacadeWallTests_Round(float Length, float Unit, int32 Lo, int32 Hi)
{
	const float Guess = FMath::FloorToFloat(Length / Unit + 0.5f);
	int32 N = FMath::IsFinite(Guess) ? int32(FMath::Clamp(Guess, float(Lo - 1), float(Hi + 1))) : Lo;
	if (FacadeWallTests_Mul(float(N) + 0.5f, Unit) <= Length) N++;
	if (FacadeWallTests_Mul(float(N) - 0.5f, Unit) > Length) N--;
	return FMath::Clamp(N, Lo, Hi);
}

// The grid the prepare pass gives a building of Kit's and what its outer corners take, with no field (CSCityFacade.usf's FacadeRoundCount,
// MassLeastGrid, MassUsualStyle and MassEat): its bays across and deep; the style every outer corner was made to take (FFacadeMassing's
// CornerFallback: INDEX_NONE for none); the bays each outer corner takes off the walls along X and along Y, which its cuts are drawn by;
// whether two bays of 0.8 of the kit's do not fit the box across or deep (its bank's Narrow counts it); and whether it is dropped, its
// corners taking every bay of a side of the grid it falls back on (FFacadeMassing::bDropped: no fallback, no bays taken then).
struct FFacadeWallTestsGrid
{
	int32 NX = 0;
	int32 NY = 0;
	int32 Fallback = INDEX_NONE;
	int32 EatX = 0;
	int32 EatY = 0;
	bool bNarrow = false;
	bool bDropped = false;
	// Worked out with the box a millionth narrower or wider it comes to another: the GPU, whose divisions may be a few ulp out, may have it
	// either way.
	bool bAmbiguous = false;

	bool Same(const FFacadeWallTestsGrid& Other) const
	{
		return NX == Other.NX && NY == Other.NY && Fallback == Other.Fallback && EatX == Other.EatX && EatY == Other.EatY && bNarrow == Other.bNarrow && bDropped == Other.bDropped;
	}
};

FFacadeWallTestsGrid FacadeWallTests_GridAt(const CSCity::FFacadeKitShape& Kit, const CSCity::FFacadeBuilding& Building, float Scale)
{
	using namespace CSCity;
	FFacadeWallTestsGrid Out;
	const float Width = FacadeWallTests_Mul(float(Building.Block.Width), Scale);
	const float Depth = FacadeWallTests_Mul(float(Building.Block.Depth), Scale);
	const float Bay = float(Kit.Bay);
	// A style's piece's width along the walls (none for the plain corner).
	auto Corner = [&Kit](int32 Style) { return FacadeCornerWidth(Kit, ECSCityCornerStyle(Style)); };
	// The style the corners take with no field: the one asked for where the kit has a piece for it, else its own.
	const int32 Asked = int32(Building.CornerStyle);
	const int32 Usual = Asked <= FacadeCornerStyles && Corner(Asked) > 0.0f ? Asked : 0;
	const float Two = FacadeWallTests_Mul(FacadeWallTests_Mul(2.0f, Bay), 0.8f);
	Out.bNarrow = !(Two <= Width) || !(Two <= Depth);
	// The fewest bays from the count rounded up whose walls keep theirs, across then deep; else the grid as rounded, two bays at least, and
	// where its corners take more than that leaves, a style that takes none on its narrower cells, or where they take a whole side, none:
	// it is dropped (the user's answer of 2026-12-11 to W2's second question).
	const int32 LeastX = FacadeLeastBays(Kit, Corner(Usual), Width);
	const int32 LeastY = LeastX > 0 ? FacadeLeastBays(Kit, Corner(Usual), Depth) : 0;
	int32 Style = Usual;
	if (LeastX > 0 && LeastY > 0)
	{
		Out.NX = LeastX;
		Out.NY = LeastY;
	}
	else
	{
		Out.NX = FMath::Max(FacadeWallTests_Round(Width, Bay, 1, FacadeWallTests_MaxBays), FacadeWallTests_MinWall);
		Out.NY = FMath::Max(FacadeWallTests_Round(Depth, Bay, 1, FacadeWallTests_MaxBays), FacadeWallTests_MinWall);
		const float CellX = Width / float(Out.NX);
		const float CellY = Depth / float(Out.NY);
		const int32 EndsX = 2 * FacadeCornerBays(Corner(Usual), CellX);
		const int32 EndsY = 2 * FacadeCornerBays(Corner(Usual), CellY);
		if (EndsX >= Out.NX || EndsY >= Out.NY)
		{
			Out.bDropped = true;
			return Out;
		}
		if (FacadeWallTests_MinWall + EndsX > Out.NX || FacadeWallTests_MinWall + EndsY > Out.NY)
		{
			const float Cell = FMath::Min(CellX, CellY);
			const int32 Square = int32(ECSCityCornerStyle::Square);
			Out.Fallback = Corner(Square) > 0.0f && FacadeCornerBays(Corner(Square), Cell) == 0 ? Square : FacadeCornerBays(Corner(0), Cell) == 0 ? 0 : FacadePlainCorner;
			Style = Out.Fallback;
		}
	}
	Out.EatX = FacadeCornerBays(Corner(Style), Width / float(Out.NX));
	Out.EatY = FacadeCornerBays(Corner(Style), Depth / float(Out.NY));
	return Out;
}

FFacadeWallTestsGrid FacadeWallTests_Grid(const CSCity::FFacadeKitShape& Kit, const CSCity::FFacadeBuilding& Building)
{
	FFacadeWallTestsGrid Out = FacadeWallTests_GridAt(Kit, Building, 1.0f);
	Out.bAmbiguous = !Out.Same(FacadeWallTests_GridAt(Kit, Building, 1.0f - 1e-6f)) || !Out.Same(FacadeWallTests_GridAt(Kit, Building, 1.0f + 1e-6f));
	return Out;
}

// The rules a draw is worked out by: round 1's (package W, in the plugin before W2: every wall two bays, a U's front part as deep as its
// notch, a size drawn again by the same key, a stacking with a short wall dropped) or W2's (the outer corners' bays besides, EatX off each
// wall along X and EatY along Y; a U's front part a bay deep at least; a size drawn again by Key + 32; after the stacking, a footprint with
// a short wall a box).
struct FFacadeWallTestsRules
{
	bool bW2 = false;
	int32 EatX = 0;
	int32 EatY = 0;
};

// Which shapes (by ECSCityMassShape's number) an NX by NY grid has room for by Rules (CSCityFacade.usf's bRoom): every size its cuts are
// drawn among has one that leaves each wall its bays. Round 1's: an L 4 x 4, a U or a T 6 x 4, a courtyard a court of two inside its ring.
void FacadeWallTests_Room(int32 NX, int32 NY, const FFacadeWallTestsRules& Rules, bool (&Room)[6])
{
	constexpr int32 W = FacadeWallTests_MinWall;
	const int32 OuterX = W + 2 * Rules.EatX;
	const int32 HalfX = W + Rules.EatX;
	const int32 OuterY = W + 2 * Rules.EatY;
	const int32 HalfY = W + Rules.EatY;
	Room[0] = true;
	Room[1] = true;
	Room[2] = HalfX <= FMath::Min(NX / 2, NX - OuterX) && HalfY <= FMath::Min(NY - OuterY, (NY + 1) / 2);
	Room[3] = NX >= W + 2 * OuterX && HalfY <= FMath::Min(NY - (Rules.bW2 ? 1 : OuterY), (NY + 1) / 2) && NY >= OuterY;
	Room[4] = NX >= 2 * HalfX + OuterX && FMath::Max(HalfY, NY / 3) <= NY - OuterY;
	Room[5] = FMath::Min(NX, NY) - 2 * (NX >= 7 && NY >= 7 ? 2 : 1) >= W;
}

bool FacadeWallTests_SameRoom(int32 NX, int32 NY, const FFacadeWallTestsRules& A, const FFacadeWallTestsRules& B)
{
	bool RoomA[6];
	bool RoomB[6];
	FacadeWallTests_Room(NX, NY, A, RoomA);
	FacadeWallTests_Room(NX, NY, B, RoomB);
	for (int32 Shape = 0; Shape < 6; Shape++) if (RoomA[Shape] != RoomB[Shape]) return false;
	return true;
}

// Bays I0..I1 across and J0..J1 deep, the ends out, as FacadeRect packs them; all 0 is none.
struct FFacadeWallTestsRect
{
	int32 I0 = 0;
	int32 I1 = 0;
	int32 J0 = 0;
	int32 J1 = 0;

	bool Has(int32 I, int32 J) const { return I >= I0 && I < I1 && J >= J0 && J < J1; }
};

struct FFacadeWallTestsTier
{
	int32 First = 0;
	int32 End = 0;
	FFacadeWallTestsRect Rect;
};

// A building's massing as a draw worked out here has it, on a grid of NX by NY bays: its footprint's cuts, its tiers (each the cells of its
// rectangle on the footprint) and, standing out, the faces (1 front, 2 right, 4 back, 8 left) and how many bays.
struct FFacadeWallTestsDraw
{
	int32 NX = 0;
	int32 NY = 0;
	ECSCityMassShape Shape = ECSCityMassShape::Box;
	ECSCityMassStack Stack = ECSCityMassStack::None;
	uint32 Faces = 0;
	int32 Depth = 0;
	FFacadeWallTestsRect Cut0;
	FFacadeWallTestsRect Cut1;
	TArray<FFacadeWallTestsTier> Tiers;
	// A size of its cuts drawn again (FacadeDrawRangeIn), and how far it fell for a short wall: 1 its stacking dropped, 2 its footprint a box.
	bool bRedrawn = false;
	int32 Fell = 0;
	// A step of its draw too close to call: the GPU may have drawn otherwise.
	bool bAmbiguous = false;

	bool OnBase(int32 I, int32 J) const { return !Cut0.Has(I, J) && !Cut1.Has(I, J); }
	bool At(int32 Tier, int32 I, int32 J) const { return Tiers.IsValidIndex(Tier) && I >= 0 && J >= 0 && I < NX && J < NY && Tiers[Tier].Rect.Has(I, J) && OnBase(I, J); }

	bool HasCell(const FFacadeWallTestsRect& Rect) const
	{
		for (int32 J = Rect.J0; J < Rect.J1; J++) for (int32 I = Rect.I0; I < Rect.I1; I++) if (OnBase(I, J)) return true;
		return false;
	}

	void AddTier(int32 First, int32 End, const FFacadeWallTestsRect& Rect)
	{
		if (End <= First || Tiers.Num() >= 3 || !HasCell(Rect)) return;
		Tiers.Add({ First, End, Rect });
	}
};

// The walls of a tier short of their bays (At: whether it has cell I, J, none off the grid): on each of the four sides, every run of its
// cells along a row or a column with no cell of the tier past them that way, against FacadeWallTests_MinWall and what the outer corners at
// the run's two ends take (EatX off a wall along X, EatY along Y; an inner corner none: CSCityFacade.usf's MassEnd). How many fall short.
template <typename FAt>
int32 FacadeWallTests_Short(int32 GridX, int32 GridY, int32 EatX, int32 EatY, const FAt& At)
{
	// An outer corner at grid vertex (VX, VY): one of the four cells round it the tier's, or two touching only at the corner
	// (FacadeCornerKind).
	auto Outer = [&At](int32 VX, int32 VY)
	{
		const bool A = At(VX - 1, VY - 1);
		const bool B = At(VX, VY - 1);
		const bool C = At(VX - 1, VY);
		const bool D = At(VX, VY);
		const int32 N = int32(A) + int32(B) + int32(C) + int32(D);
		return N == 1 || (N == 2 && A == D);
	};
	int32 Short = 0;
	const FIntPoint Outward[4] = { FIntPoint(0, 1), FIntPoint(1, 0), FIntPoint(0, -1), FIntPoint(-1, 0) };
	for (const FIntPoint& Out : Outward)
	{
		// Along the rows for the front and back, the columns for the sides; one step past the end closes the last run. The wall stands on
		// the line of vertices past its cells that way.
		const bool bRows = Out.Y != 0;
		const int32 Lines = bRows ? GridY : GridX;
		const int32 Steps = bRows ? GridX : GridY;
		const int32 Eat = bRows ? EatX : EatY;
		for (int32 Line = 0; Line < Lines; Line++)
		{
			const int32 Edge = Line + (Out.X + Out.Y > 0 ? 1 : 0);
			int32 Run = 0;
			for (int32 Step = 0; Step <= Steps; Step++)
			{
				const int32 I = bRows ? Step : Line;
				const int32 J = bRows ? Line : Step;
				if (Step < Steps && At(I, J) && !At(I + Out.X, J + Out.Y))
				{
					Run++;
					continue;
				}
				if (Run > 0)
				{
					int32 Least = FacadeWallTests_MinWall;
					for (const int32 V : { Step - Run, Step }) Least += (bRows ? Outer(V, Edge) : Outer(Edge, V)) ? Eat : 0;
					Short += Run < Least ? 1 : 0;
				}
				Run = 0;
			}
		}
	}
	return Short;
}

// Whether every wall of every tier of a draw keeps its bays by Rules.
bool FacadeWallTests_Walled(const FFacadeWallTestsDraw& Draw, const FFacadeWallTestsRules& Rules)
{
	for (int32 Tier = 0; Tier < Draw.Tiers.Num(); Tier++) if (FacadeWallTests_Short(Draw.NX, Draw.NY, Rules.EatX, Rules.EatY, [&Draw, Tier](int32 I, int32 J) { return Draw.At(Tier, I, J); }) > 0) return false;
	return true;
}

// Building with the kit's odds, on a grid of NX by NY bays and S storeys, drawn by Rules (FacadePrepareCS's massing).
FFacadeWallTestsDraw FacadeWallTests_Massing(const CSCity::FFacadeKitShape& Kit, const CSCity::FFacadeBuilding& Building, int32 NX, int32 NY, int32 S, const FFacadeWallTestsRules& Rules)
{
	FFacadeWallTestsDraw Out;
	Out.NX = NX;
	Out.NY = NY;
	const uint32 Seed = Building.Seed;
	auto Draw = [Seed](uint32 Key) { return FacadeWallTests_Draw(Seed, Key); };
	auto DrawRange = [Seed](uint32 Key, int32 Lo, int32 Hi) { return FacadeWallTests_DrawRange(Seed, Key, Lo, Hi); };
	// A size drawn over Lo..Hi as it always was, kept in Lo2..Hi2, else drawn again over those (FacadeDrawRangeIn).
	auto DrawIn = [Seed, &Rules, &Out](uint32 Key, int32 Lo, int32 Hi, int32 Lo2, int32 Hi2)
	{
		const int32 Drawn = FacadeWallTests_DrawRange(Seed, Key, Lo, Hi);
		if (Drawn >= Lo2 && Drawn <= Hi2) return Drawn;
		Out.bRedrawn = true;
		return FacadeWallTests_DrawRange(Seed, Key + (Rules.bW2 ? 32u : 0u), Lo2, Hi2);
	};
	auto Rect = [](int32 I0, int32 I1, int32 J0, int32 J1) { return FFacadeWallTestsRect{ I0, I1, J0, J1 }; };
	// What the walls between two outer corners (Outer) and between an outer and an inner one (Half) need along X and along Y.
	constexpr int32 W = FacadeWallTests_MinWall;
	const int32 OuterX = W + 2 * Rules.EatX;
	const int32 HalfX = W + Rules.EatX;
	const int32 OuterY = W + 2 * Rules.EatY;
	const int32 HalfY = W + Rules.EatY;

	// The footprint: asked for or drawn by the odds among the shapes the grid can be cut for at all, drawn again among those it has room
	// for when it has none for that; a box where it has room for none. Cuts come from the back (row 0).
	ECSCityMassShape Shape = Building.Shape;
	const bool Fits[6] = { true, true, NX >= 2 && NY >= 2, NX >= 3 && NY >= 2, NX >= 3 && NY >= 2, NX >= 3 && NY >= 3 };
	bool Room[6];
	FacadeWallTests_Room(NX, NY, Rules, Room);
	if (Shape == ECSCityMassShape::Auto)
	{
		const float Weights[5] = { Kit.ShapeWeights[0], Kit.ShapeWeights[1], Kit.ShapeWeights[2], Kit.ShapeWeights[3], Kit.ShapeWeights[4] };
		Shape = ECSCityMassShape(FacadeWallTests_Pick(Fits, Weights, Draw(1u), Out.bAmbiguous));
		if (!Room[int32(Shape)]) Shape = ECSCityMassShape(FacadeWallTests_Pick(Room, Weights, Draw(1u), Out.bAmbiguous));
	}
	if (!Room[int32(Shape)]) Shape = ECSCityMassShape::Box;
	if (Shape == ECSCityMassShape::L)
	{
		const int32 A = DrawIn(2u, 1, FMath::Max(1, NX / 2), HalfX, FMath::Min(NX / 2, NX - OuterX));
		const int32 B = DrawIn(3u, 1, FMath::Max(1, FMath::Min(NY - 1, (NY + 1) / 2)), HalfY, FMath::Min(NY - OuterY, (NY + 1) / 2));
		Out.Cut0 = Draw(4u) < 0.5f ? Rect(0, A, 0, B) : Rect(NX - A, NX, 0, B);
	}
	else if (Shape == ECSCityMassShape::U)
	{
		const int32 A = DrawIn(2u, 1, FMath::Max(1, NX - 2), W, NX - 2 * OuterX);
		const int32 I0 = DrawIn(3u, 1, NX - 1 - A, OuterX, NX - OuterX - A);
		const int32 B = DrawIn(4u, 1, FMath::Max(1, FMath::Min(NY - 1, (NY + 1) / 2)), HalfY, FMath::Min(NY - (Rules.bW2 ? 1 : OuterY), (NY + 1) / 2));
		Out.Cut0 = Rect(I0, I0 + A, 0, B);
	}
	else if (Shape == ECSCityMassShape::T)
	{
		const int32 A = DrawIn(2u, 1, FMath::Max(1, (NX - 1) / 2), HalfX, (NX - OuterX) / 2);
		const int32 B = DrawIn(3u, FMath::Max(1, NY / 3), NY - 1, FMath::Max(HalfY, NY / 3), NY - OuterY);
		Out.Cut0 = Rect(0, A, 0, B);
		Out.Cut1 = Rect(NX - A, NX, 0, B);
	}
	else if (Shape == ECSCityMassShape::Courtyard)
	{
		const int32 Ring = NX >= 7 && NY >= 7 ? 2 : 1;
		Out.Cut0 = Rect(Ring, NX - Ring, Ring, NY - Ring);
	}

	// The stacking: asked for or drawn (with no field, what the field wants of the faces changes nothing, locked or not).
	ECSCityMassStack Stack = Building.Stack;
	if (Stack == ECSCityMassStack::Auto)
	{
		if (S >= 6 && Shape == ECSCityMassShape::Box && NX * NY >= 4 && Draw(5u) < Kit.PodiumChance) Stack = ECSCityMassStack::PodiumTower;
		else if (Kit.OverhangChance > 0.0f && S >= 3 && Draw(7u) < Kit.OverhangChance) Stack = ECSCityMassStack::Overhang;
		else if (S >= Kit.MinSetbackStoreys && NY >= 2 && Draw(6u) < Kit.SetbackChance) Stack = ECSCityMassStack::Setback;
		else Stack = ECSCityMassStack::None;
	}
	uint32 Faces = 0;
	if (Stack == ECSCityMassStack::Overhang)
	{
		ECSCityMassOverhang Where = Building.Overhang;
		if (Where == ECSCityMassOverhang::Auto)
		{
			const float Roll = Draw(8u);
			Where = Roll < 0.45f ? ECSCityMassOverhang::Front : Roll < 0.7f ? ECSCityMassOverhang::Sides : Roll < 0.9f ? ECSCityMassOverhang::FrontAndSides : ECSCityMassOverhang::AllRound;
		}
		Faces = Where == ECSCityMassOverhang::Front ? 1u : Where == ECSCityMassOverhang::Sides ? 10u : Where == ECSCityMassOverhang::FrontAndSides ? 11u : 15u;
	}

	const FFacadeWallTestsRect Whole = Rect(0, NX, 0, NY);
	if (Stack == ECSCityMassStack::Setback && S >= 2 && NY >= 2)
	{
		const int32 K1 = FMath::Clamp(FacadeWallTests_FloorLerp(S, 0.4f, 0.75f, Draw(9u), Out.bAmbiguous), 1, S - 1);
		const int32 FrontRows = NY >= 5 && Draw(10u) < 0.5f ? 2 : 1;
		const bool bAllRound = NX >= 4 && NY >= 4 && Draw(11u) < 0.35f;
		const FFacadeWallTestsRect Upper = bAllRound ? Rect(1, NX - 1, 1, NY - FrontRows) : Rect(0, NX, 0, NY - FrontRows);
		if (Out.HasCell(Upper))
		{
			Out.AddTier(0, K1, Whole);
			int32 Rows = 0;
			for (int32 J = Upper.J1 - 1; J >= 0 && Rows == 0; J--) if (Out.HasCell(Rect(Upper.I0, Upper.I1, J, J + 1))) Rows = J + 1;
			const FFacadeWallTestsRect Top = Rect(Upper.I0, Upper.I1, Upper.J0, FMath::Max(Rows - 1, 0));
			if (S - K1 >= 6 && Rows >= 3 && Out.HasCell(Top) && Draw(12u) < 0.6f)
			{
				const int32 K2 = K1 + (S - K1) / 2;
				Out.AddTier(K1, K2, Upper);
				Out.AddTier(K2, S, Top);
			}
			else Out.AddTier(K1, S, Upper);
		}
		else Stack = ECSCityMassStack::None;
	}
	else if (Stack == ECSCityMassStack::PodiumTower && S >= 2 && NX * NY >= 2)
	{
		const int32 Podium = FMath::Clamp(DrawRange(13u, 1, 3), 1, S - 1);
		int32 TW = FMath::Clamp(FacadeWallTests_FloorLerp(NX, 0.45f, 0.7f, Draw(14u), Out.bAmbiguous), 1, NX);
		int32 TD = FMath::Clamp(FacadeWallTests_FloorLerp(NY, 0.45f, 0.7f, Draw(15u), Out.bAmbiguous), 1, NY);
		if (TW == NX && TD == NY)
		{
			if (NX >= 2) TW = NX - 1;
			else TD = NY - 1;
		}
		const int32 I0 = (NX - TW) / 2;
		const int32 J0 = (NY - TD) / 2;
		const FFacadeWallTestsRect Tower = Rect(I0, I0 + TW, J0, J0 + TD);
		if (Out.HasCell(Tower))
		{
			Out.AddTier(0, Podium, Whole);
			Out.AddTier(Podium, S, Tower);
		}
		else Stack = ECSCityMassStack::None;
	}
	else if (Stack == ECSCityMassStack::Overhang && S >= 2)
	{
		// The base is the footprint less rows of bays on the sides that stand out; those it has no room for stay flush.
		const int32 Bays = FMath::Min(FMath::Max(Kit.OverhangBays, 1), 16);
		bool bFront = (Faces & 1u) != 0u;
		bool bRight = (Faces & 2u) != 0u;
		bool bBack = (Faces & 4u) != 0u;
		bool bLeft = (Faces & 8u) != 0u;
		if (bFront && bBack && NY <= 2 * Bays) bBack = false;
		if (bFront && NY <= Bays) bFront = false;
		if (bBack && NY <= Bays) bBack = false;
		if (bLeft && bRight && NX <= 2 * Bays)
		{
			bLeft = false;
			bRight = false;
		}
		if (bLeft && NX <= Bays) bLeft = false;
		if (bRight && NX <= Bays) bRight = false;
		const FFacadeWallTestsRect Lower = Rect(bLeft ? Bays : 0, bRight ? NX - Bays : NX, bBack ? Bays : 0, bFront ? NY - Bays : NY);
		const int32 Podium = FMath::Clamp(DrawRange(16u, 1, 2), 1, S - 1);
		if ((bFront || bBack || bLeft || bRight) && Out.HasCell(Lower))
		{
			Out.Faces = (bFront ? 1u : 0u) | (bRight ? 2u : 0u) | (bBack ? 4u : 0u) | (bLeft ? 8u : 0u);
			Out.Depth = Bays;
			Out.AddTier(0, Podium, Lower);
			Out.AddTier(Podium, S, Whole);
		}
		else Stack = ECSCityMassStack::None;
	}
	else Stack = ECSCityMassStack::None;
	if (Stack == ECSCityMassStack::None) Out.AddTier(0, S, Whole);

	// A wall short of its bays: no stacking, the whole footprint one tier; by W2's rules then a box.
	for (int32 Fall = 0; Fall < (Rules.bW2 ? 2 : 1); Fall++)
	{
		if (FacadeWallTests_Walled(Out, Rules)) break;
		Out.Fell = Fall + 1;
		if (Fall == 0)
		{
			Stack = ECSCityMassStack::None;
			Out.Faces = 0u;
			Out.Depth = 0;
		}
		else
		{
			Shape = ECSCityMassShape::Box;
			Out.Cut0 = FFacadeWallTestsRect();
			Out.Cut1 = FFacadeWallTestsRect();
		}
		Out.Tiers.Reset();
		Out.AddTier(0, S, Whole);
	}
	Out.Shape = Shape;
	Out.Stack = Stack;
	return Out;
}

// Whether the GPU's massing is a draw's: its grid, shape, stacking and overhang, and every tier's storeys and cells.
bool FacadeWallTests_Same(const FFacadeWallTestsDraw& Draw, const CSCity::FFacadeMassing& Massing)
{
	if (Massing.GridX != Draw.NX || Massing.GridY != Draw.NY || Massing.Shape != Draw.Shape || Massing.Stack != Draw.Stack || Massing.OverhangFaces != Draw.Faces
		|| Massing.OverhangDepth != Draw.Depth || Massing.Tiers.Num() != Draw.Tiers.Num()) return false;
	for (int32 Tier = 0; Tier < Massing.Tiers.Num(); Tier++)
	{
		if (Massing.Tiers[Tier].First != Draw.Tiers[Tier].First || Massing.Tiers[Tier].End != Draw.Tiers[Tier].End) return false;
		for (int32 J = 0; J < Massing.GridY; J++) for (int32 I = 0; I < Massing.GridX; I++) if (Massing.At(Tier, I, J) != Draw.At(Tier, I, J)) return false;
	}
	return true;
}

// Whether tier Tier has every cell of the grid but those in Holes.
bool FacadeWallTests_AllBut(const CSCity::FFacadeMassing& Massing, int32 Tier, std::initializer_list<FFacadeWallTestsRect> Holes)
{
	for (int32 J = 0; J < Massing.GridY; J++)
	{
		for (int32 I = 0; I < Massing.GridX; I++)
		{
			bool bHole = false;
			for (const FFacadeWallTestsRect& Hole : Holes) bHole |= Hole.Has(I, J);
			if (Massing.At(Tier, I, J) == bHole) return false;
		}
	}
	return true;
}

// A box kit as CSCityTests.cpp's: 3 m bays, 4 m storeys, a parapet, 40 cm corners (which take no bays). No pipes or attachments: their
// passes look through every building of a write.
CSCity::FFacadeKitShape FacadeWallTests_Kit()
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
	Kit.Bounds[int32(EFacadeSlot::Corner)] = FBox(FVector(0.0, -40.0, 0.0), FVector(40.0, 0.0, 400.0));
	return Kit;
}

// The kit's odds: even for every shape, every stacking likely, overhangs Bays deep.
void FacadeWallTests_EvenOdds(CSCity::FFacadeKitShape& Kit, int32 Bays, int32 MinSetbackStoreys)
{
	for (float& Weight : Kit.ShapeWeights) Weight = 1.0f;
	Kit.SetbackChance = 0.5f;
	Kit.PodiumChance = 0.25f;
	Kit.OverhangChance = 0.25f;
	Kit.MinSetbackStoreys = MinSetbackStoreys;
	Kit.OverhangBays = Bays;
}

// A corner piece Size wide along both walls (a round one, as CSCityTests.cpp's CSCityTests_SetCorner has it): the kit's own (Auto) or a
// corner style's.
void FacadeWallTests_SetCorner(CSCity::FFacadeKitShape& Kit, ECSCityCornerStyle Style, double Size)
{
	const int32 Slot = CSCity::FacadeCornerSlot(Style, CSCity::EFacadeCornerPiece::Corner);
	Kit.bHas[Slot] = true;
	Kit.Bounds[Slot] = FBox(FVector(0.0, -Size, 0.0), FVector(Size, 0.0, 400.0));
}

// Building Index of a batch: a box Width by Depth and S storeys of FacadeWallTests_Kit's, 60 m from the one before in rows of 128 (nothing
// of one reaches another), its front +Y.
CSCity::FFacadeBuilding FacadeWallTests_Box(int32 Index, double Width, double Depth, int32 S, uint32 Seed, ECSCityMassShape Shape, ECSCityMassStack Stack,
	ECSCityMassOverhang Overhang = ECSCityMassOverhang::Auto)
{
	CSCity::FFacadeBuilding Building;
	Building.Block.Base = FVector(6000.0 * (Index % 128), 6000.0 * (Index / 128), 0.0);
	Building.Block.Front = FVector2D(0.0, 1.0);
	Building.Block.Width = Width;
	Building.Block.Depth = Depth;
	Building.Block.Height = 400.0 * S;
	Building.Seed = Seed;
	Building.Shape = Shape;
	Building.Stack = Stack;
	Building.Overhang = Overhang;
	return Building;
}

// The same, NX by NY whole bays of FacadeWallTests_Kit's.
CSCity::FFacadeBuilding FacadeWallTests_Building(int32 Index, int32 NX, int32 NY, int32 S, uint32 Seed, ECSCityMassShape Shape, ECSCityMassStack Stack,
	ECSCityMassOverhang Overhang = ECSCityMassOverhang::Auto)
{
	return FacadeWallTests_Box(Index, 300.0 * NX, 300.0 * NY, S, Seed, Shape, Stack, Overhang);
}

// Each building's massing (Buildings' order), a few thousand buildings a write.
TArray<CSCity::FFacadeMassing> FacadeWallTests_Mass(const CSCity::FFacadeKitShape& Kit, TConstArrayView<CSCity::FFacadeBuilding> Buildings)
{
	constexpr int32 Batch = 4096;
	TArray<CSCity::FFacadeMassing> Out;
	for (int32 First = 0; First < Buildings.Num(); First += Batch) Out.Append(CSCity::MassFacades(Kit, Buildings.Slice(First, FMath::Min(Batch, Buildings.Num() - First))));
	return Out;
}

// What FacadeWallTests_Check found of a batch past its own tests: the buildings massed otherwise than round 1 had them; those W2 leaves alone
// (round 1's grid, no corner taking a bay, no size drawn again by either rules, room for the same shapes by both); those whose outer corners
// were made to take a style that takes no bays, and those that keep corners that take some; those dropped, their corners taking a whole side;
// those whose box two bays of 0.8 of the kit's do not fit across or deep; the narrowest bay of the others over the kit's; and those with a
// step of a draw too close to call.
struct FFacadeWallTestsTally
{
	int32 Changed = 0;
	int32 Alone = 0;
	int32 Fallbacks = 0;
	int32 Eaten = 0;
	int32 Dropped = 0;
	int32 Narrow = 0;
	double Narrowest = TNumericLimits<double>::Max();
	int32 Ambiguous = 0;
};

// Each building's massing (Massing, in Buildings' order) as the rules have it: the grid and the corners' fallback the GPU gave are the
// prepare pass's (FacadeWallTests_Grid), a building dropped where it says (with its grid and storeys, no tiers) and no other, no bay under
// 0.8 of the kit's in a box two of those fit; every wall of every tier keeps two bays
// besides what the outer corners at its ends take; the shape is the one asked for where the grid has room for it (else a box), a shape
// drawn one it has room for; the stacking is the one asked for or none; the massing is W2's draw (FacadeWallTests_Massing); and a building
// W2 leaves alone is massed as round 1 had it. The first few failures are told.
FFacadeWallTestsTally FacadeWallTests_Check(FAutomationTestBase& Test, const FString& Case, const CSCity::FFacadeKitShape& Kit, TConstArrayView<CSCity::FFacadeBuilding> Buildings,
	TConstArrayView<CSCity::FFacadeMassing> Massing)
{
	FFacadeWallTestsTally Tally;
	if (!Test.TestEqual(Case + TEXT(": a massing a building"), Massing.Num(), Buildings.Num())) return Tally;
	int32 Grid = 0;
	int32 Thin = 0;
	int32 Short = 0;
	int32 Room = 0;
	int32 Stacked = 0;
	int32 Drawn = 0;
	int32 Moved = 0;
	int32 Told = 0;
	auto Tell = [&](const TCHAR* What, int32 Index, const FFacadeWallTestsGrid& Want)
	{
		if (Told++ >= 8) return;
		const CSCity::FFacadeBuilding& Asked = Buildings[Index];
		const CSCity::FFacadeMassing& Got = Massing[Index];
		Test.AddInfo(FString::Printf(TEXT("%s, %s: building %d, %.0f x %.0f cm, corner style %d, seed %u, asked shape %d stacking %d overhang %d%s; want %d x %d bays, fallback %d%s, corners taking %d and %d bays; got %d x %d bays, %d storeys, fallback %d%s, shape %d stacking %d, %d tiers, faces %u by %d"),
			*Case, What, Index, Asked.Block.Width, Asked.Block.Depth, int32(Asked.CornerStyle), Asked.Seed, int32(Asked.Shape), int32(Asked.Stack), int32(Asked.Overhang), Asked.bLockMassing ? TEXT(", locked") : TEXT(""),
			Want.NX, Want.NY, Want.Fallback, Want.bDropped ? TEXT(", dropped") : TEXT(""), Want.EatX, Want.EatY, Got.GridX, Got.GridY, Got.Storeys, Got.CornerFallback, Got.bDropped ? TEXT(", dropped") : TEXT(""),
			int32(Got.Shape), int32(Got.Stack), Got.Tiers.Num(), Got.OverhangFaces, Got.OverhangDepth));
	};
	const float Bay = float(Kit.Bay);
	const FFacadeWallTestsRules Before{};
	for (int32 Index = 0; Index < Buildings.Num(); Index++)
	{
		const CSCity::FFacadeBuilding& Building = Buildings[Index];
		const CSCity::FFacadeMassing& M = Massing[Index];
		const FFacadeWallTestsGrid G = FacadeWallTests_Grid(Kit, Building);
		if (G.bAmbiguous)
		{
			Tally.Ambiguous++;
			continue;
		}
		const int32 S = FacadeWallTests_Round(float(Building.Block.Height), float(Kit.Storey), 1, 255);
		if (G.bDropped || M.bDropped)
		{
			if (G.bDropped && M.bDropped && M.GridX == G.NX && M.GridY == G.NY && M.Storeys == S && M.CornerFallback == INDEX_NONE && M.Tiers.Num() == 0)
			{
				Tally.Dropped++;
				Tally.Narrow += G.bNarrow ? 1 : 0;
				continue;
			}
			Grid++;
			Tell(G.bDropped ? TEXT("not dropped as its corners take a whole side, or not its grid") : TEXT("dropped, its corners leaving every side a wall"), Index, G);
			continue;
		}
		if (M.GridX != G.NX || M.GridY != G.NY || M.Storeys != S || M.CornerFallback != G.Fallback || M.Tiers.Num() == 0)
		{
			Grid++;
			Tell(TEXT("not the grid or corners the prepare pass gives"), Index, G);
			continue;
		}
		Tally.Fallbacks += G.Fallback != INDEX_NONE ? 1 : 0;
		Tally.Eaten += G.Fallback == INDEX_NONE && (G.EatX > 0 || G.EatY > 0) ? 1 : 0;
		Tally.Narrow += G.bNarrow ? 1 : 0;
		if (!G.bNarrow)
		{
			const double Narrowest = FMath::Min(Building.Block.Width / M.GridX, Building.Block.Depth / M.GridY) / Kit.Bay;
			Tally.Narrowest = FMath::Min(Tally.Narrowest, Narrowest);
			if (Narrowest < 0.8 - 1e-4)
			{
				Thin++;
				Tell(TEXT("bays under 0.8 of the kit's"), Index, G);
			}
		}
		bool bWalled = true;
		for (int32 Tier = 0; Tier < M.Tiers.Num() && bWalled; Tier++) bWalled = FacadeWallTests_Short(M.GridX, M.GridY, G.EatX, G.EatY, [&M, Tier](int32 I, int32 J) { return M.At(Tier, I, J); }) == 0;
		if (!bWalled)
		{
			Short++;
			Tell(TEXT("a wall short of two bays besides what its corners take"), Index, G);
		}
		const FFacadeWallTestsRules Now{ true, G.EatX, G.EatY };
		bool Rooms[6];
		FacadeWallTests_Room(M.GridX, M.GridY, Now, Rooms);
		const ECSCityMassShape Shape = Building.Shape == ECSCityMassShape::Auto ? M.Shape : Building.Shape;
		if (M.Shape != (Rooms[int32(Shape)] ? Shape : ECSCityMassShape::Box))
		{
			Room++;
			Tell(TEXT("not the shape asked for where there is room for it, nor a box"), Index, G);
		}
		if (Building.Stack != ECSCityMassStack::Auto && M.Stack != Building.Stack && M.Stack != ECSCityMassStack::None)
		{
			Stacked++;
			Tell(TEXT("neither the stacking asked for nor none"), Index, G);
		}

		// As W2 draws it, and as round 1 did on the grid it rounded.
		const FFacadeWallTestsDraw After = FacadeWallTests_Massing(Kit, Building, G.NX, G.NY, S, Now);
		const int32 RX = FacadeWallTests_Round(float(Building.Block.Width), Bay, 1, FacadeWallTests_MaxBays);
		const int32 RY = FacadeWallTests_Round(float(Building.Block.Depth), Bay, 1, FacadeWallTests_MaxBays);
		const FFacadeWallTestsDraw Round1 = FacadeWallTests_Massing(Kit, Building, RX, RY, S, Before);
		if (After.bAmbiguous || Round1.bAmbiguous)
		{
			Tally.Ambiguous++;
			continue;
		}
		if (!FacadeWallTests_Same(After, M))
		{
			Drawn++;
			Tell(TEXT("not massed as W2 draws it"), Index, G);
		}
		const bool bSame = FacadeWallTests_Same(Round1, M);
		Tally.Changed += bSame ? 0 : 1;
		if (G.NX != RX || G.NY != RY || G.EatX != 0 || G.EatY != 0 || G.Fallback != INDEX_NONE || After.bRedrawn || Round1.bRedrawn || !FacadeWallTests_SameRoom(RX, RY, Now, Before)) continue;
		Tally.Alone++;
		if (!bSame)
		{
			Moved++;
			Tell(TEXT("left alone by W2 but massed otherwise than round 1"), Index, G);
		}
	}
	Test.TestEqual(Case + TEXT(": grids or corners not as the prepare pass gives them"), Grid, 0);
	Test.TestEqual(Case + TEXT(": bays under 0.8 of the kit's in a box two of those fit"), Thin, 0);
	Test.TestEqual(Case + TEXT(": walls short of two bays besides what their corners take"), Short, 0);
	Test.TestEqual(Case + TEXT(": shapes not the one asked for where there is room for it, nor a box"), Room, 0);
	Test.TestEqual(Case + TEXT(": stackings neither the one asked for nor none"), Stacked, 0);
	Test.TestEqual(Case + TEXT(": buildings not massed as W2 draws them"), Drawn, 0);
	Test.TestEqual(Case + TEXT(": buildings W2 leaves alone massed otherwise than round 1"), Moved, 0);
	// Nearly every draw is worked out: the checks above are not left empty.
	Test.TestTrue(Case + TEXT(": few draws too close to call"), Tally.Ambiguous * 100 <= Buildings.Num());
	Test.AddInfo(FString::Printf(TEXT("%s: %d buildings, %d massed otherwise than round 1 (%.1f %%); %d left alone by W2, all kept; %d keep corners that take bays, %d made to take a style that takes none, %d dropped, their corners taking a whole side; %d too narrow for two bays of 0.8 of the kit's, the narrowest bay of the others %.3f of the kit's; %d too close to call"),
		*Case, Buildings.Num(), Tally.Changed, 100.0 * Tally.Changed / FMath::Max(Buildings.Num() - Tally.Ambiguous, 1), Tally.Alone, Tally.Eaten, Tally.Fallbacks, Tally.Dropped, Tally.Narrow,
		Tally.Narrowest < TNumericLimits<double>::Max() ? Tally.Narrowest : 0.0, Tally.Ambiguous));
	return Tally;
}
}

// Every shape (box, L, U, T, courtyard) with every stacking (none, a setback, a podium and tower, an overhang on each set of sides) asked
// for, every other building locked, on every box of 1 to 12 bays across by 1 to 10 deep (a box a bay across or deep is given two), of 1, 3, 7
// and 16 storeys, each with a seed of its own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeWallForcedTest, "PCGPlugins.CSRoadNet.City.FacadeWall.Forced",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeWallForcedTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	const FFacadeKitShape Kit = FacadeWallTests_Kit();
	struct FStacking
	{
		ECSCityMassStack Stack;
		ECSCityMassOverhang Overhang;
	};
	const ECSCityMassShape Shapes[] = { ECSCityMassShape::Box, ECSCityMassShape::L, ECSCityMassShape::U, ECSCityMassShape::T, ECSCityMassShape::Courtyard };
	const FStacking Stackings[] = { { ECSCityMassStack::None, ECSCityMassOverhang::Auto }, { ECSCityMassStack::Setback, ECSCityMassOverhang::Auto }, { ECSCityMassStack::PodiumTower, ECSCityMassOverhang::Auto },
		{ ECSCityMassStack::Overhang, ECSCityMassOverhang::Front }, { ECSCityMassStack::Overhang, ECSCityMassOverhang::Sides }, { ECSCityMassStack::Overhang, ECSCityMassOverhang::FrontAndSides },
		{ ECSCityMassStack::Overhang, ECSCityMassOverhang::AllRound } };
	const int32 Storeys[] = { 1, 3, 7, 16 };
	TArray<FFacadeBuilding> Buildings;
	auto Add = [&Buildings](int32 NX, int32 NY, int32 S, ECSCityMassShape Shape, const FStacking& Stacking)
	{
		const int32 Index = Buildings.Num();
		FFacadeBuilding Building = FacadeWallTests_Building(Index, NX, NY, S, FacadeWallTests_Hash(uint32(Index) * 0x9E3779B1u + 0x57u), Shape, Stacking.Stack, Stacking.Overhang);
		Building.bLockMassing = (Index & 1) != 0;
		Buildings.Add(Building);
	};
	for (int32 NX = 1; NX <= 12; NX++) for (int32 NY = 1; NY <= 10; NY++) for (const ECSCityMassShape Shape : Shapes) for (const FStacking& Stacking : Stackings) for (const int32 S : Storeys) Add(NX, NY, S, Shape, Stacking);
	const FFacadeWallTestsTally Tally = FacadeWallTests_Check(*this, TEXT("asked for"), Kit, Buildings, FacadeWallTests_Mass(Kit, Buildings));
	TestTrue(TEXT("asked for: many left alone by W2, to keep"), Tally.Alone * 10 > Buildings.Num());
	return true;
}

// Drawn: shapes, stackings and an overhang's sides from a kit with even odds for every shape and every stacking likely (overhangs one bay
// deep, then two), on every box of 1 to 16 bays by 1 to 12, of 2 to 24 storeys; every shape and stacking is still drawn somewhere. Then
// with the kit class's own odds (UCSCityFacadeKit's defaults) on a street's plots: told how many of them W2 changes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeWallAutoTest, "PCGPlugins.CSRoadNet.City.FacadeWall.Auto",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeWallAutoTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	const int32 Storeys[] = { 2, 4, 6, 9, 14, 24 };
	for (const int32 Bays : { 1, 2 })
	{
		FFacadeKitShape Kit = FacadeWallTests_Kit();
		FacadeWallTests_EvenOdds(Kit, Bays, Bays == 1 ? 4 : 2);
		TArray<FFacadeBuilding> Buildings;
		for (int32 NX = 1; NX <= 16; NX++) for (int32 NY = 1; NY <= 12; NY++) for (const int32 S : Storeys) for (int32 Seed = 0; Seed < 4; Seed++)
			Buildings.Add(FacadeWallTests_Building(Buildings.Num(), NX, NY, S, FacadeWallTests_Hash(uint32(Buildings.Num()) * 0x85EBCA77u + uint32(Bays)), ECSCityMassShape::Auto, ECSCityMassStack::Auto));
		const TArray<FFacadeMassing> Massing = FacadeWallTests_Mass(Kit, Buildings);
		const FString Case = FString::Printf(TEXT("even odds, overhangs %d deep"), Bays);
		const FFacadeWallTestsTally Tally = FacadeWallTests_Check(*this, Case, Kit, Buildings, Massing);
		TestTrue(Case + TEXT(": many left alone by W2, to keep"), Tally.Alone * 10 > Buildings.Num());
		TSet<int32> Shapes;
		TSet<int32> Stacks;
		TSet<uint32> Sides;
		for (const FFacadeMassing& Drawn : Massing)
		{
			Shapes.Add(int32(Drawn.Shape));
			Stacks.Add(int32(Drawn.Stack));
			if (Drawn.OverhangDepth > 0) Sides.Add(Drawn.OverhangFaces);
		}
		TestEqual(Case + TEXT(": every shape still drawn"), Shapes.Num(), 5);
		TestEqual(Case + TEXT(": every stacking still drawn"), Stacks.Num(), 4);
		TestTrue(Case + TEXT(": the front, the sides, both and all round still standing out"), Sides.Contains(1u) && Sides.Contains(10u) && Sides.Contains(11u) && Sides.Contains(15u));
	}

	// The kit class's own odds, on plots of 3 to 8 bays by 2 to 7 and 2 to 8 storeys.
	const UCSCityFacadeKit* Defaults = GetDefault<UCSCityFacadeKit>();
	FFacadeKitShape City = FacadeWallTests_Kit();
	const float Weights[5] = { Defaults->BoxWeight, Defaults->LWeight, Defaults->UWeight, Defaults->TWeight, Defaults->CourtyardWeight };
	for (int32 K = 0; K < 5; K++) City.ShapeWeights[K] = FMath::Max(Weights[K], 0.0f);
	City.SetbackChance = FMath::Clamp(Defaults->SetbackChance, 0.0f, 1.0f);
	City.PodiumChance = FMath::Clamp(Defaults->PodiumChance, 0.0f, 1.0f);
	City.OverhangChance = FMath::Clamp(Defaults->OverhangChance, 0.0f, 1.0f);
	City.MinSetbackStoreys = FMath::Max(Defaults->MinSetbackStoreys, 2);
	City.OverhangBays = FMath::Clamp(Defaults->OverhangBays, 1, 4);
	TArray<FFacadeBuilding> Plots;
	for (int32 NX = 3; NX <= 8; NX++) for (int32 NY = 2; NY <= 7; NY++) for (int32 S = 2; S <= 8; S++) for (int32 Seed = 0; Seed < 8; Seed++)
		Plots.Add(FacadeWallTests_Building(Plots.Num(), NX, NY, S, FacadeWallTests_Hash(uint32(Plots.Num()) * 0xC2B2AE3Du + 0x17u), ECSCityMassShape::Auto, ECSCityMassStack::Auto));
	FacadeWallTests_Check(*this, TEXT("the kit class's odds, a street's plots"), City, Plots, FacadeWallTests_Mass(City, Plots));
	return true;
}

// Small grids, each with what it must come to whatever its seed (eight of them a case), FacadeWallTests_Kit's corners taking no bays: an L
// needs 4 x 4 bays and cuts 2 x 2 there; a U 6 x 3 (W2: its front part a bay deep at least), its notch 2 x 2; a T 6 x 4, its corners 2 x 2;
// a courtyard 4 x 4 with a court of 2 x 2, and on 8 x 8 a ring two deep round 4 x 4; an overhang whose base would be a bay deep or across
// stands flush; a box a bay across or deep is given two (MassLeastGrid): an L asked of it a box, a setback along it kept, an overhang at
// the front of one a bay deep flush.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeWallSmallTest, "PCGPlugins.CSRoadNet.City.FacadeWall.Small",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeWallSmallTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	const FFacadeKitShape Kit = FacadeWallTests_Kit();
	constexpr int32 Seeds = 8;
	TArray<FFacadeBuilding> Buildings;
	auto Add = [&Buildings](int32 NX, int32 NY, int32 S, ECSCityMassShape Shape, ECSCityMassStack Stack = ECSCityMassStack::None, ECSCityMassOverhang Overhang = ECSCityMassOverhang::Auto)
	{
		const int32 First = Buildings.Num();
		for (int32 Seed = 0; Seed < Seeds; Seed++) Buildings.Add(FacadeWallTests_Building(Buildings.Num(), NX, NY, S, FacadeWallTests_Hash(uint32(Buildings.Num()) + 0x3C6EF372u), Shape, Stack, Overhang));
		return First;
	};
	const int32 L3x6 = Add(3, 6, 3, ECSCityMassShape::L);
	const int32 L4x4 = Add(4, 4, 3, ECSCityMassShape::L);
	const int32 U5x4 = Add(5, 4, 3, ECSCityMassShape::U);
	const int32 U6x3 = Add(6, 3, 3, ECSCityMassShape::U);
	const int32 U6x4 = Add(6, 4, 3, ECSCityMassShape::U);
	const int32 T5x6 = Add(5, 6, 3, ECSCityMassShape::T);
	const int32 T6x4 = Add(6, 4, 3, ECSCityMassShape::T);
	const int32 C3x5 = Add(3, 5, 3, ECSCityMassShape::Courtyard);
	const int32 C4x4 = Add(4, 4, 3, ECSCityMassShape::Courtyard);
	const int32 C8x8 = Add(8, 8, 3, ECSCityMassShape::Courtyard);
	const int32 Front2x2 = Add(2, 2, 6, ECSCityMassShape::Box, ECSCityMassStack::Overhang, ECSCityMassOverhang::Front);
	const int32 Front2x3 = Add(2, 3, 6, ECSCityMassShape::Box, ECSCityMassStack::Overhang, ECSCityMassOverhang::Front);
	const int32 Round4x3 = Add(4, 3, 6, ECSCityMassShape::Box, ECSCityMassStack::Overhang, ECSCityMassOverhang::AllRound);
	const int32 Round4x4 = Add(4, 4, 6, ECSCityMassShape::Box, ECSCityMassStack::Overhang, ECSCityMassOverhang::AllRound);
	const int32 Thin1x5 = Add(1, 5, 8, ECSCityMassShape::L);
	const int32 Thin1x6 = Add(1, 6, 12, ECSCityMassShape::Box, ECSCityMassStack::Setback);
	const int32 Thin5x1 = Add(5, 1, 6, ECSCityMassShape::Box, ECSCityMassStack::Overhang, ECSCityMassOverhang::Front);
	const TArray<FFacadeMassing> Massing = FacadeWallTests_Mass(Kit, Buildings);
	FacadeWallTests_Check(*this, TEXT("small"), Kit, Buildings, Massing);
	if (Massing.Num() != Buildings.Num()) return false;

	// Whether every seed of a case comes to what Want says: a box of one tier; Shape with the cells in Holes cut away, one tier; flush.
	auto Every = [&Massing](int32 First, TFunctionRef<bool(const FFacadeMassing&)> Want)
	{
		for (int32 K = 0; K < Seeds; K++) if (!Want(Massing[First + K])) return false;
		return true;
	};
	auto IsBox = [](const FFacadeMassing& Got) { return Got.Shape == ECSCityMassShape::Box && Got.Stack == ECSCityMassStack::None && Got.Tiers.Num() == 1 && FacadeWallTests_AllBut(Got, 0, {}); };
	auto IsCut = [&Every](int32 First, ECSCityMassShape Shape, std::initializer_list<FFacadeWallTestsRect> Holes)
	{
		return Every(First, [Shape, Holes](const FFacadeMassing& Got) { return Got.Shape == Shape && Got.Tiers.Num() == 1 && FacadeWallTests_AllBut(Got, 0, Holes); });
	};
	auto IsFlush = [](const FFacadeMassing& Got) { return Got.Stack == ECSCityMassStack::None && Got.OverhangDepth == 0 && Got.Tiers.Num() == 1; };
	TestTrue(TEXT("L on 3 x 6: no room for a cut and the rest beside it two bays each, a box"), Every(L3x6, IsBox));
	TestTrue(TEXT("L on 4 x 4: a back corner of 2 x 2 cut away"), Every(L4x4, [](const FFacadeMassing& Got)
		{ return Got.Shape == ECSCityMassShape::L && Got.Tiers.Num() == 1 && (FacadeWallTests_AllBut(Got, 0, { { 0, 2, 0, 2 } }) || FacadeWallTests_AllBut(Got, 0, { { 2, 4, 0, 2 } })); }));
	TestTrue(TEXT("U on 5 x 4: no room for a notch and two wings of two bays, a box"), Every(U5x4, IsBox));
	TestTrue(TEXT("U on 6 x 3: the notch 2 x 2 in the middle of the back, its front part a bay deep"), IsCut(U6x3, ECSCityMassShape::U, { { 2, 4, 0, 2 } }));
	TestTrue(TEXT("U on 6 x 4: the notch 2 x 2 in the middle of the back"), IsCut(U6x4, ECSCityMassShape::U, { { 2, 4, 0, 2 } }));
	TestTrue(TEXT("T on 5 x 6: no room for a stem and two notches of two bays, a box"), Every(T5x6, IsBox));
	TestTrue(TEXT("T on 6 x 4: both back corners 2 x 2 cut away"), IsCut(T6x4, ECSCityMassShape::T, { { 0, 2, 0, 2 }, { 4, 6, 0, 2 } }));
	TestTrue(TEXT("courtyard on 3 x 5: a court a bay across, a box"), Every(C3x5, IsBox));
	TestTrue(TEXT("courtyard on 4 x 4: a court of 2 x 2"), IsCut(C4x4, ECSCityMassShape::Courtyard, { { 1, 3, 1, 3 } }));
	TestTrue(TEXT("courtyard on 8 x 8: a ring two deep round a court of 4 x 4"), IsCut(C8x8, ECSCityMassShape::Courtyard, { { 2, 6, 2, 6 } }));
	TestTrue(TEXT("overhang at the front of 2 x 2: its base a bay deep, flush"), Every(Front2x2, IsFlush));
	TestTrue(TEXT("overhang at the front of 2 x 3: a base of 2 x 2 under the whole"), Every(Front2x3, [](const FFacadeMassing& Got)
		{ return Got.Stack == ECSCityMassStack::Overhang && Got.OverhangFaces == 1u && Got.Tiers.Num() == 2 && FacadeWallTests_AllBut(Got, 0, { { 0, 2, 2, 3 } }) && FacadeWallTests_AllBut(Got, 1, {}); }));
	TestTrue(TEXT("overhang all round 4 x 3: its base a bay deep, flush"), Every(Round4x3, IsFlush));
	TestTrue(TEXT("overhang all round 4 x 4: a base of 2 x 2 under the whole"), Every(Round4x4, [](const FFacadeMassing& Got)
		{ return Got.Stack == ECSCityMassStack::Overhang && Got.OverhangFaces == 15u && Got.Tiers.Num() == 2 && FacadeWallTests_AllBut(Got, 0, { { 0, 4, 0, 1 }, { 0, 4, 3, 4 }, { 0, 1, 1, 3 }, { 3, 4, 1, 3 } }) && FacadeWallTests_AllBut(Got, 1, {}); }));
	TestTrue(TEXT("a bay across, an L asked for: two bays across, a box of one tier"), Every(Thin1x5, [&IsBox](const FFacadeMassing& Got) { return Got.GridX == 2 && IsBox(Got); }));
	TestTrue(TEXT("a bay across, a setback asked for: two bays across, the setback kept"), Every(Thin1x6, [](const FFacadeMassing& Got)
		{ return Got.GridX == 2 && Got.Stack == ECSCityMassStack::Setback && Got.Tiers.Num() >= 2; }));
	TestTrue(TEXT("a bay deep, an overhang at the front asked for: two bays deep, its base a bay deep, a box of one tier"), Every(Thin5x1, [&IsBox](const FFacadeMassing& Got) { return Got.GridY == 2 && IsBox(Got); }));
	return true;
}

// Corner pieces a bay wide and more (CityEditGpu wave 12 W2, the user's ruling of 12-10: the two bays of a wall do not count its corners'):
// kits whose own corner is a round piece a bay wide, two bays wide, two bays wide with a square corner besides, and a kit with a pilaster
// of its own and round pieces a bay and two bays wide for the Round and RoundLarge styles, which its buildings ask for in turn; all with
// even odds, on boxes of 4.39 to 30.38 m across by 4.63 to 30.03 m deep (none a whole count of bays, none on a tie), of 3 and 8 storeys.
// Each is checked as FacadeWallTests_Check does; some keep corners that take bays, some are made to take a style that takes none and some,
// their corners taking a whole side, are dropped (the user's answer of 2026-12-11 to W2's second question). Then boxes that come to what they
// must whatever their seed, and the bank's count of the boxes too narrow for two bays of 0.8 of its kit's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityFacadeWallCornersTest, "PCGPlugins.CSRoadNet.City.FacadeWall.Corners",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityFacadeWallCornersTest::RunTest(const FString& Parameters)
{
	using namespace CSCity;
	FFacadeKitShape Round = FacadeWallTests_Kit();
	FacadeWallTests_EvenOdds(Round, 1, 2);
	FacadeWallTests_SetCorner(Round, ECSCityCornerStyle::Auto, 300.0);
	FFacadeKitShape Large = Round;
	FacadeWallTests_SetCorner(Large, ECSCityCornerStyle::Auto, 600.0);
	FFacadeKitShape Square = Large;
	FacadeWallTests_SetCorner(Square, ECSCityCornerStyle::Square, 40.0);
	FFacadeKitShape Styles = FacadeWallTests_Kit();
	FacadeWallTests_EvenOdds(Styles, 1, 2);
	FacadeWallTests_SetCorner(Styles, ECSCityCornerStyle::Round, 300.0);
	FacadeWallTests_SetCorner(Styles, ECSCityCornerStyle::RoundLarge, 600.0);
	struct FCornerKit
	{
		const TCHAR* Name;
		const FFacadeKitShape* Kit;
		// Some of its buildings keep corners that take bays and some fall back.
		bool bBoth;
	};
	const FCornerKit Kits[] = { { TEXT("round a bay"), &Round, true }, { TEXT("round two bays"), &Large, true }, { TEXT("round two bays, a square corner besides"), &Square, true },
		{ TEXT("a pilaster, round styles"), &Styles, false } };
	const ECSCityCornerStyle Asks[] = { ECSCityCornerStyle::Auto, ECSCityCornerStyle::Round, ECSCityCornerStyle::RoundLarge };
	for (const FCornerKit& Each : Kits)
	{
		const bool bStyles = Each.Kit == &Styles;
		TArray<FFacadeBuilding> Buildings;
		for (int32 KX = 0; KX < 24; KX++) for (int32 KY = 0; KY < 21; KY++) for (const int32 S : { 3, 8 })
		{
			const int32 Index = Buildings.Num();
			FFacadeBuilding Building = FacadeWallTests_Box(Index, 439.0 + 113.0 * KX, 463.0 + 127.0 * KY, S, FacadeWallTests_Hash(uint32(Index) * 0x27D4EB2Fu + 0x61u), ECSCityMassShape::Auto, ECSCityMassStack::Auto);
			if (bStyles) Building.CornerStyle = Asks[Index % 3];
			Buildings.Add(Building);
		}
		const FString Case = FString::Printf(TEXT("corners %s"), Each.Name);
		const FFacadeWallTestsTally Tally = FacadeWallTests_Check(*this, Case, *Each.Kit, Buildings, FacadeWallTests_Mass(*Each.Kit, Buildings));
		TestTrue(Case + TEXT(": some made to take a style that takes no bays"), Tally.Fallbacks > 0);
		TestTrue(Case + TEXT(": some dropped, their corners taking a whole side"), Tally.Dropped > 0);
		if (Each.bBoth) TestTrue(Case + TEXT(": many keep corners that take bays"), Tally.Eaten * 10 > Buildings.Num());
		else TestTrue(Case + TEXT(": many left alone by W2, to keep"), Tally.Alone * 10 > Buildings.Num());
	}

	// What these come to, eight seeds each, a box of 3 storeys.
	auto Every = [](const FFacadeKitShape& Kit, double Width, double Depth, ECSCityCornerStyle Style, ECSCityMassShape Shape, TFunctionRef<bool(const FFacadeMassing&)> Want)
	{
		TArray<FFacadeBuilding> Buildings;
		for (int32 Seed = 0; Seed < 8; Seed++)
		{
			FFacadeBuilding Building = FacadeWallTests_Box(Seed, Width, Depth, 3, FacadeWallTests_Hash(uint32(Seed) + 0x165667B1u), Shape, ECSCityMassStack::None);
			Building.CornerStyle = Style;
			Buildings.Add(Building);
		}
		const TArray<FFacadeMassing> Massing = MassFacades(Kit, Buildings);
		if (Massing.Num() != Buildings.Num()) return false;
		for (const FFacadeMassing& Got : Massing) if (!Want(Got)) return false;
		return true;
	};
	auto Grid = [](int32 NX, int32 NY, int32 Fallback) { return [NX, NY, Fallback](const FFacadeMassing& Got) { return !Got.bDropped && Got.GridX == NX && Got.GridY == NY && Got.CornerFallback == Fallback; }; };
	auto Dropped = [](int32 NX, int32 NY) { return [NX, NY](const FFacadeMassing& Got) { return Got.bDropped && Got.GridX == NX && Got.GridY == NY && Got.CornerFallback == INDEX_NONE && Got.Tiers.Num() == 0; }; };
	const ECSCityCornerStyle Own = ECSCityCornerStyle::Auto;
	const ECSCityMassShape Box = ECSCityMassShape::Box;
	TestTrue(TEXT("round a bay, 18 x 10 m: 6 x 4 bays, the corners' two walls 2.5 m bays, its corners kept"), Every(Round, 1800.0, 1000.0, Own, Box, Grid(6, 4, INDEX_NONE)));
	TestTrue(TEXT("round a bay, 18 x 9 m: no room for 4 bays deep, its sides a bay of wall, 6 x 3 and the plain corner"), Every(Round, 1800.0, 900.0, Own, Box, Grid(6, 3, FacadePlainCorner)));
	TestTrue(TEXT("round a bay, a drum of 6 x 6 m: 2 x 2, all corner, dropped"), Every(Round, 600.0, 600.0, Own, Box, Dropped(2, 2)));
	TestTrue(TEXT("round a bay, a capsule of 12 x 6 m: 4 x 2, its sides all corner, dropped"), Every(Round, 1200.0, 600.0, Own, Box, Dropped(4, 2)));
	TestTrue(TEXT("round two bays, 18 x 18 m: 6 x 6, its corners kept"), Every(Large, 1800.0, 1800.0, Own, Box, Grid(6, 6, INDEX_NONE)));
	TestTrue(TEXT("round two bays, 18 x 14 m: no room for 6 bays deep, its sides a bay of wall, 6 x 5 and the plain corner"), Every(Large, 1800.0, 1400.0, Own, Box, Grid(6, 5, FacadePlainCorner)));
	TestTrue(TEXT("round two bays, 18 x 12 m: 6 x 4, its sides all corner, dropped"), Every(Large, 1800.0, 1200.0, Own, Box, Dropped(6, 4)));
	TestTrue(TEXT("round two bays and a square corner, 18 x 14 m: the square one"), Every(Square, 1800.0, 1400.0, Own, Box, Grid(6, 5, int32(ECSCityCornerStyle::Square))));
	TestTrue(TEXT("round two bays and a square corner, 18 x 12 m: its sides all corner, dropped all the same"), Every(Square, 1800.0, 1200.0, Own, Box, Dropped(6, 4)));
	TestTrue(TEXT("a pilaster, Round asked of 18 x 9 m: the kit's own"), Every(Styles, 1800.0, 900.0, ECSCityCornerStyle::Round, Box, Grid(6, 3, 0)));
	TestTrue(TEXT("a pilaster, RoundLarge asked of 18 x 18 m: kept"), Every(Styles, 1800.0, 1800.0, ECSCityCornerStyle::RoundLarge, Box, Grid(6, 6, INDEX_NONE)));
	TestTrue(TEXT("round a bay, an L asked of 18 x 18 m: no room for a cut with its walls three bays each, a box"), Every(Round, 1800.0, 1800.0, Own, ECSCityMassShape::L, [](const FFacadeMassing& Got)
		{ return Got.GridX == 6 && Got.GridY == 6 && Got.Shape == ECSCityMassShape::Box; }));
	TestTrue(TEXT("round a bay, an L asked of 21 x 21 m: a back corner of 3 x 3 cut away"), Every(Round, 2100.0, 2100.0, Own, ECSCityMassShape::L, [](const FFacadeMassing& Got)
		{ return Got.Shape == ECSCityMassShape::L && Got.Tiers.Num() == 1 && (FacadeWallTests_AllBut(Got, 0, { { 0, 3, 0, 3 } }) || FacadeWallTests_AllBut(Got, 0, { { 4, 7, 0, 3 } })); }));

	// The bank counts the boxes two bays of 0.8 of its kit's (2.4 m here) do not fit across or deep, and gives them two all the same: 3 m and
	// 4.7 m across, 4.5 m deep.
	TArray<FFacadeBuilding> Narrow;
	const FVector2D Sizes[] = { FVector2D(300.0, 1200.0), FVector2D(470.0, 900.0), FVector2D(490.0, 900.0), FVector2D(1200.0, 1200.0), FVector2D(2000.0, 450.0) };
	for (const FVector2D& Size : Sizes) Narrow.Add(FacadeWallTests_Box(Narrow.Num(), Size.X, Size.Y, 3, FacadeWallTests_Hash(uint32(Narrow.Num()) + 0x61C88647u), Box, ECSCityMassStack::None));
	TArray<FFacadeMassing> Given;
	const TArray<FFacadeBankResult> Results = FacadeBanksForTest({ FacadeWallTests_Kit() }, Narrow, nullptr, &Given);
	if (TestEqual(TEXT("narrow: one bank"), Results.Num(), 1))
	{
		TestEqual(TEXT("narrow: the boxes too narrow for two bays counted"), Results[0].Narrow, 3);
		TestEqual(TEXT("narrow: none dropped, the kit's corners taking no bays of them"), Results[0].Dropped, 0);
	}
	bool bTwo = Given.Num() == Narrow.Num();
	for (const FFacadeMassing& Got : Given) bTwo &= Got.GridX >= 2 && Got.GridY >= 2;
	TestTrue(TEXT("narrow: two bays all the same"), bTwo);

	// The bank counts the buildings it dropped apart from its own, which it alone lists: of a drum, a capsule, a box that keeps its corners
	// and one that falls back, with corners two bays wide, two dropped and two listed.
	TArray<FFacadeBuilding> Mixed;
	const FVector2D MixedSizes[] = { FVector2D(1200.0, 1200.0), FVector2D(1800.0, 1200.0), FVector2D(1800.0, 1800.0), FVector2D(1800.0, 1400.0) };
	for (const FVector2D& Size : MixedSizes) Mixed.Add(FacadeWallTests_Box(Mixed.Num(), Size.X, Size.Y, 3, FacadeWallTests_Hash(uint32(Mixed.Num()) + 0x7F4A7C15u), Box, ECSCityMassStack::None));
	const TArray<FFacadeBankResult> Counted = FacadeBanksForTest({ Large }, Mixed);
	if (TestEqual(TEXT("dropped: one bank"), Counted.Num(), 1)) TestTrue(TEXT("dropped: two counted, the other two its buildings with their bays"), Counted[0].Dropped == 2 && Counted[0].Buildings == 2 && Counted[0].Threads == 6 * 6 + 6 * 5);
	return true;
}

#endif
