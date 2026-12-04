// Bridge-support layout in the road network's metre space (Y up). Build lays out a whole network's piers at once; FLayout keeps them and lays
// out again only the islands an edit reaches (CityEditGpu C3 P6, 2026-11-30). Used by the network's preview (CSRoadNetworkPreview.cpp) and by
// the piers that follow the road map (CSRoadBridgePiers.h); checked by PCGPlugins.CSRoadNet.Bridge.Placement (Tests/CSRoadTrafficTests.cpp) and
// Bridge.Islands* (Tests/CSRoadBridgeIslandTests.cpp). No terrain or renderer dependencies.
//
// Rules (what is implemented):
//  - A road's piers stand on its candidates: each span of an elevated deck (Spacing apart, kept Margin from its ends) tries five shifts in turn
//    and takes the first one high enough above the ground, clear of every other deck between its footing and its top, and not within
//    2 Footprint of a pier already down, on any road, in the order the roads are laid out. Only that last test depends on the order.
//  - An island: the elevated roads whose candidates come within 2 Footprint of each other (5 x 5 cells of 2 Footprint and a slightly looser
//    distance than the test), joined. Piers of different islands never meet the test, so an island laid out alone, its roads in the layout's
//    order, comes out pier for pier as Build lays out the whole network in that order (Bridge.IslandsRandomEdits).
//  - The obstruction test reads decks, never piers, so it joins nothing: a deck that changes, comes or goes dirties every island with a
//    candidate in the 64 m cells it is listed in for the test, before and after (the very cells the test looks it up in).
//  - The layout's order: each road's Order (FRoadIn), then its key. A road keeps it as long as its key, so an edit never reorders other roads.
//  - The ground under a candidate is asked for once, the first time the candidate is tried, and kept while the road's deck and the spacing
//    stay (ForgetGround asks again).
//  - A deck with a point not finite or past 1e7 m, a width not finite or past 1000 m, or listed in more than 1024 cells either way, or a road
//    of more than 65536 spans, is left out: no piers and no obstruction (before, Build could loop over billions of cells for one).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace CSRoadBridge
{
struct FPoint
{
	float X = 0, Y = 0, Z = 0;
};
inline FPoint Lerp(FPoint A, FPoint B, float T) { return {A.X + (B.X - A.X) * T, A.Y + (B.Y - A.Y) * T, A.Z + (B.Z - A.Z) * T}; }
inline float Distance(FPoint A, FPoint B) { return std::sqrt((A.X - B.X) * (A.X - B.X) + (A.Y - B.Y) * (A.Y - B.Y) + (A.Z - B.Z) * (A.Z - B.Z)); }

struct FDeck
{
	std::vector<FPoint> Points;
	float Width = 8;
	float Bottom = -0.7f;
	bool bElevated = false;
};
struct FPier
{
	FPoint Top, Direction;
	float Ground = 0;
	float Width = 8;
	int Road = -1;
};
struct FSettings
{
	float Spacing = 30;
	float MinHeight = 3;
	float Footprint = 3;
};

inline FPoint Sample(const FDeck& Deck, float At, FPoint& Direction)
{
	for (int I = 1; I < int(Deck.Points.size()); ++I)
	{
		const FPoint A = Deck.Points[I - 1], B = Deck.Points[I];
		const float Length = Distance(A, B);
		if (Length <= 1e-5f) continue;
		if (At <= Length || I + 1 == int(Deck.Points.size()))
		{
			Direction = {(B.X - A.X) / Length, (B.Y - A.Y) / Length, (B.Z - A.Z) / Length};
			return Lerp(A, B, std::clamp(At / Length, 0.0f, 1.0f));
		}
		At -= Length;
	}
	Direction = {1, 0, 0};
	return Deck.Points.empty() ? FPoint{} : Deck.Points.back();
}

inline bool ObstructedBy(FPoint Top, float Ground, float Radius, const FDeck& Other)
{
	for (int I = 1; I < int(Other.Points.size()); ++I)
	{
		const FPoint A = Other.Points[I - 1], B = Other.Points[I];
		const float X = B.X - A.X, Z = B.Z - A.Z;
		const float Denominator = X * X + Z * Z;
		const float T = Denominator > 1e-6f ? std::clamp(((Top.X - A.X) * X + (Top.Z - A.Z) * Z) / Denominator, 0.0f, 1.0f) : 0;
		const FPoint Near = Lerp(A, B, T);
		if (Near.Y < Ground - 0.5f || Near.Y > Top.Y + 0.1f) continue;
		const float Clearance = Other.Width * 0.5f + Radius + 1;
		if ((Top.X - Near.X) * (Top.X - Near.X) + (Top.Z - Near.Z) * (Top.Z - Near.Z) < Clearance * Clearance) return true;
	}
	return false;
}

inline bool Obstructed(FPoint Top, float Ground, float Radius, int Road, const std::vector<FDeck>& Decks)
{
	for (int R = 0; R < int(Decks.size()); ++R) if (R != Road && ObstructedBy(Top, Ground, Radius, Decks[R])) return true;
	return false;
}

// Build's steps, each written once and used by Build and FLayout alike, so that both come out bit for bit the same.

inline FSettings Clamped(FSettings Settings)
{
	Settings.Spacing = std::isfinite(Settings.Spacing) ? std::clamp(Settings.Spacing, 8.0f, 100.0f) : 30.0f;
	Settings.MinHeight = std::isfinite(Settings.MinHeight) ? std::max(1.0f, Settings.MinHeight) : 3.0f;
	Settings.Footprint = std::isfinite(Settings.Footprint) ? std::clamp(Settings.Footprint, 0.5f, 10.0f) : 3.0f;
	return Settings;
}

// The cells of the obstruction test (64 m) and of the piers already down (2 Footprint), and a cell's key.
inline int Cell(float Value) { return int(std::floor(Value / 64.0f)); }
inline int PierCell(float Value, const FSettings& Settings) { return int(std::floor(Value / (Settings.Footprint * 2))); }
inline std::uint64_t CellKey(int X, int Z) { return (std::uint64_t(std::uint32_t(X)) << 32) | std::uint32_t(Z); }

// Whether a deck can be laid out at all (the guard in the rules above), the cell count aside.
inline bool Sound(const FDeck& Deck)
{
	if (!(std::fabs(Deck.Width) <= 1000.0f)) return false;
	for (const FPoint& P : Deck.Points) if (!(std::fabs(P.X) <= 1e7f && std::fabs(P.Y) <= 1e7f && std::fabs(P.Z) <= 1e7f)) return false;
	return true;
}

// The 64 m cells a deck is listed in for the obstruction test: its box on x and z, widened by its half width, 0.71 Footprint and a metre.
// False for a deck with no points, or left out (Sound, or more than 1024 cells either way).
struct FCells
{
	int X0 = 0, X1 = -1, Z0 = 0, Z1 = -1;
};
inline bool DeckCells(const FDeck& Deck, const FSettings& Settings, FCells& Out)
{
	if (Deck.Points.empty() || !Sound(Deck)) return false;
	float MinX = Deck.Points[0].X, MaxX = MinX, MinZ = Deck.Points[0].Z, MaxZ = MinZ;
	for (FPoint P : Deck.Points)
	{
		MinX = std::min(MinX, P.X);
		MaxX = std::max(MaxX, P.X);
		MinZ = std::min(MinZ, P.Z);
		MaxZ = std::max(MaxZ, P.Z);
	}
	const float Radius = Deck.Width * 0.5f + Settings.Footprint * 0.71f + 1;
	Out.X0 = Cell(MinX - Radius);
	Out.X1 = Cell(MaxX + Radius);
	Out.Z0 = Cell(MinZ - Radius);
	Out.Z1 = Cell(MaxZ + Radius);
	return Out.X1 - Out.X0 < 1024 && Out.Z1 - Out.Z0 < 1024;
}

// An elevated deck's spans: kept Margin (at least 5 m, half its width) from both ends, where it meets junctions and ramps. False for a road
// with no piers: not elevated, under two points, too short, or of more than 65536 spans.
struct FSpans
{
	float Length = 0;
	float Margin = 0;
	float Span = 0;
	int Count = 0;
};
inline bool MakeSpans(const FDeck& Deck, const FSettings& Settings, FSpans& Out)
{
	if (!Deck.bElevated || Deck.Points.size() < 2) return false;
	float Length = 0;
	for (int I = 1; I < int(Deck.Points.size()); ++I) Length += Distance(Deck.Points[I - 1], Deck.Points[I]);
	const float Margin = std::max(5.0f, Deck.Width * 0.5f);
	if (!std::isfinite(Length) || Length < 2 * Margin) return false;
	const float Ceiling = std::ceil((Length - 2 * Margin) / Settings.Spacing);
	if (!(Ceiling <= 65536.0f)) return false;
	Out.Length = Length;
	Out.Margin = Margin;
	Out.Count = std::max(1, int(Ceiling));
	Out.Span = (Length - 2 * Margin) / Out.Count;
	return true;
}

// A span's candidates, tried in this order: its middle, then a quarter and nearly half a span either way.
inline constexpr float Shifts[5] = {0.0f, -0.25f, 0.25f, -0.45f, 0.45f};
inline FPoint Candidate(const FDeck& Deck, const FSpans& Spans, int Index, int Shift, FPoint& Direction)
{
	FPoint Top = Sample(Deck, Spans.Margin + (Index + 0.5f + Shifts[Shift]) * Spans.Span, Direction);
	Top.Y += Deck.Bottom;
	return Top;
}

// One road's spans in order, each the first of its candidates high enough above the ground, unobstructed and not a duplicate; the spans
// skipped. Candidate(Index, Shift, Direction) gives a candidate's top, GroundAt(Top, Index, Shift) the ground under it,
// Obstructed(Top, Ground) and Duplicate(Top) the tests, Place(Index, Shift, Top, Direction, Ground) puts the pier down.
template <typename TCandidate, typename TGround, typename TObstructed, typename TDuplicate, typename TPlace>
int PlaceRoad(const FSettings& Settings, const FSpans& Spans, TCandidate&& CandidateAt, TGround&& GroundAt, TObstructed&& IsObstructed, TDuplicate&& IsDuplicate,
	TPlace&& Place)
{
	int Skipped = 0;
	for (int I = 0; I < Spans.Count; ++I)
	{
		bool bPlaced = false;
		for (int Shift = 0; Shift < 5; ++Shift)
		{
			FPoint Direction;
			const FPoint Top = CandidateAt(I, Shift, Direction);
			const float Ground = GroundAt(Top, I, Shift);
			if (!std::isfinite(Ground) || !std::isfinite(Top.Y) || Top.Y - Ground < Settings.MinHeight) continue;
			if (IsObstructed(Top, Ground)) continue;
			if (IsDuplicate(Top)) continue;
			Place(I, Shift, Top, Direction, Ground);
			bPlaced = true;
			break;
		}
		if (!bPlaced) ++Skipped;
	}
	return Skipped;
}

// Whether a pier already down lies within 2 Footprint of Top. Cells lists them by their 2 Footprint cell (a cell's key to a list of items),
// TopOf gives an item's top.
template <typename TCells, typename TTopOf>
bool Duplicate(FPoint Top, const FSettings& Settings, const TCells& Cells, TTopOf&& TopOf)
{
	const int PX = PierCell(Top.X, Settings), PZ = PierCell(Top.Z, Settings);
	for (int X = PX - 1; X <= PX + 1; ++X) for (int Z = PZ - 1; Z <= PZ + 1; ++Z)
	{
		const auto Nearby = Cells.find(CellKey(X, Z));
		if (Nearby == Cells.end()) continue;
		for (const auto& Item : Nearby->second)
		{
			const FPoint Existing = TopOf(Item);
			const float DX = Top.X - Existing.X, DZ = Top.Z - Existing.Z;
			if (DX * DX + DZ * DZ < Settings.Footprint * Settings.Footprint * 4) return true;
		}
	}
	return false;
}

template <typename TGround>
std::vector<FPier> Build(const std::vector<FDeck>& Decks, FSettings Settings, TGround GroundAt, int& Skipped)
{
	std::vector<FPier> Result;
	Skipped = 0;
	Settings = Clamped(Settings);
	// Query only nearby roads; a city snapshot can contain thousands of sampled edges.
	std::unordered_map<std::uint64_t, std::vector<int>> NearbyRoads;
	std::unordered_map<std::uint64_t, std::vector<int>> NearbyPiers;
	std::vector<char> Listed(Decks.size(), 0);
	for (int R = 0; R < int(Decks.size()); ++R)
	{
		FCells Cells;
		if (!DeckCells(Decks[R], Settings, Cells)) continue;
		Listed[R] = 1;
		for (int X = Cells.X0; X <= Cells.X1; ++X) for (int Z = Cells.Z0; Z <= Cells.Z1; ++Z) NearbyRoads[CellKey(X, Z)].push_back(R);
	}
	for (int R = 0; R < int(Decks.size()); ++R)
	{
		const FDeck& Deck = Decks[R];
		FSpans Spans;
		if (!Listed[R] || !MakeSpans(Deck, Settings, Spans)) continue;
		Skipped += PlaceRoad(Settings, Spans,
			[&](int I, int Shift, FPoint& Direction) { return Candidate(Deck, Spans, I, Shift, Direction); },
			[&](FPoint Top, int, int) { return GroundAt(Top); },
			[&](FPoint Top, float Ground)
			{
				const auto Nearby = NearbyRoads.find(CellKey(Cell(Top.X), Cell(Top.Z)));
				if (Nearby == NearbyRoads.end()) return false;
				for (int Other : Nearby->second) if (Other != R && ObstructedBy(Top, Ground, Settings.Footprint * 0.71f, Decks[Other])) return true;
				return false;
			},
			[&](FPoint Top) { return Duplicate(Top, Settings, NearbyPiers, [&Result](int Index) { return Result[Index].Top; }); },
			[&](int, int, FPoint Top, FPoint Direction, float Ground)
			{
				NearbyPiers[CellKey(PierCell(Top.X, Settings), PierCell(Top.Z, Settings))].push_back(int(Result.size()));
				Result.push_back({Top, Direction, Ground, Deck.Width, R});
			});
	}
	return Result;
}

// A float as a word that sorts as the float does (negative below positive): for FRoadIn::Order.
inline std::uint32_t OrderWord(float Value)
{
	std::uint32_t Bits = 0;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	return (Bits & 0x80000000u) ? ~Bits : (Bits | 0x80000000u);
}

// A road as FLayout takes it. Key tells it apart (the road map's: FTileRoad::Key, or a whole build's); Source is whatever its deck is made
// from, compared word for word to tell whether it changed; Order is where it comes among the roads (lowest first, then by key).
struct FRoadIn
{
	std::uint64_t Key = 0;
	std::vector<std::uint32_t> Source;
	std::array<std::uint32_t, 12> Order{};
	FDeck Deck;
};

// What changed of a pier, by its road and span: came or moved (bHas, Pier is where it is now), or went (Pier is where it was).
struct FPierChange
{
	std::uint64_t Key = 0;
	int Span = 0;
	bool bHas = false;
	FPier Pier;
};

struct FLayoutStats
{
	// What is held.
	int Roads = 0;
	int Elevated = 0;
	int Islands = 0;
	int LargestIsland = 0;
	int Piers = 0;
	int Skipped = 0;
	// The last call that laid anything out: roads whose deck came or changed, roads gone, islands laid out and their roads, the ground asked
	// for and found held, the piers that came, moved or went, and how long it took.
	int Changed = 0;
	int Gone = 0;
	int IslandsLaidOut = 0;
	int RoadsLaidOut = 0;
	int GroundCalls = 0;
	int GroundHeld = 0;
	int PierChanges = 0;
	double Milliseconds = 0;
};

// Bridge piers laid out island by island and kept: an edit lays out again only the islands it reaches, each with its roads in the layout's
// order, and comes out pier for pier as Build lays out every road in that order (the rules above).
class FLayout
{
public:
	using FGroundAt = std::function<float(FPoint)>;

	FLayout();
	~FLayout();
	FLayout(FLayout&& Other) noexcept;
	FLayout& operator=(FLayout&& Other) noexcept;

	// Everything let go.
	void Reset();
	// The settings from now on (clamped as Build clamps them). With roads held and other settings, every island is laid out again: the ground
	// kept unless the spacing moved the candidates. OutChanges, when given, gets what changed.
	void SetSettings(const FSettings& Settings, const FGroundAt& GroundAt, std::vector<FPierChange>* OutChanges);
	// The roads that came or may have changed (one whose source is held as it is, is left alone) and the roads gone (keys not held: nothing).
	// The islands they reach, and those whose ground was forgotten, are laid out again.
	void Update(std::vector<FRoadIn>&& Changed, const std::vector<std::uint64_t>& Gone, const FGroundAt& GroundAt, std::vector<FPierChange>* OutChanges);
	// Every road there is: those held and not among Roads go, the rest as Update.
	void Replace(std::vector<FRoadIn>&& Roads, const FGroundAt& GroundAt, std::vector<FPierChange>* OutChanges);
	bool Holds(std::uint64_t Key, const std::vector<std::uint32_t>& Source) const;
	// The ground under the candidates in a box of the layout's space (x and z), or under all of them, is asked for again: their islands are
	// laid out at the next Update (an empty one will do).
	void ForgetGround(float MinX, float MinZ, float MaxX, float MaxZ);
	void ForgetGround();
	bool HasForgotten() const;

	const FSettings& GetSettings() const;
	// The roads held, in no particular order.
	std::vector<std::uint64_t> Keys() const;
	int NumRoads() const;
	int NumPiers() const;
	int NumSkipped() const;
	const FLayoutStats& GetStats() const;
	// Every pier held, by its road and span (roads in no particular order).
	void ForEachPier(const std::function<void(std::uint64_t Key, int Span, const FPier& Pier)>& Visit) const;

	// Tests: every road held in the layout's order; their decks so, as Build takes them; the piers as Build lists them from those decks (Road:
	// the index in that order); the islands, each its roads in order, the islands by their first road.
	std::vector<std::uint64_t> RoadsInOrder() const;
	std::vector<FDeck> DecksInOrder() const;
	std::vector<FPier> PiersInOrder() const;
	std::vector<std::vector<std::uint64_t>> Islands() const;

private:
	struct FState;
	std::unique_ptr<FState> State;
};
}
