#include "CSRoadBridgePlacement.h"

#include <chrono>
#include <unordered_set>
#include <utility>

namespace CSRoadBridge
{
namespace
{
// A road as the layout holds it.
struct FLayoutRoad
{
	FRoadIn In;
	// Listed for the obstruction test (its cells), and its spans with their candidates when it has piers to lay out.
	bool bListed = false;
	FCells Cells;
	bool bSpans = false;
	FSpans Spans;
	// Span * 5 + shift: each candidate's top and direction, the ground under it once asked for.
	std::vector<FPoint> Tops;
	std::vector<FPoint> Directions;
	std::vector<float> Ground;
	std::vector<std::uint8_t> Traced;
	// Its piers by span, as last laid out.
	std::vector<FPier> Piers;
	std::vector<std::uint8_t> Has;
	int NumPiers = 0;
	int Skipped = 0;
	int Island = -1;
};

// The roads of an island in the layout's order; a dirty one is laid out again at the next settle.
struct FLayoutIsland
{
	std::vector<std::uint64_t> Roads;
	bool bAlive = false;
	bool bDirty = false;
};

bool CSRoadBridge_SameBits(float A, float B) { return std::memcmp(&A, &B, sizeof(float)) == 0; }

bool CSRoadBridge_SamePoint(const FPoint& A, const FPoint& B) { return CSRoadBridge_SameBits(A.X, B.X) && CSRoadBridge_SameBits(A.Y, B.Y) && CSRoadBridge_SameBits(A.Z, B.Z); }

// What a pier is drawn from: where it stands and how it turns, the ground under it, the deck's width.
bool CSRoadBridge_SamePier(const FPier& A, const FPier& B)
{
	return CSRoadBridge_SamePoint(A.Top, B.Top) && CSRoadBridge_SamePoint(A.Direction, B.Direction) && CSRoadBridge_SameBits(A.Ground, B.Ground) && CSRoadBridge_SameBits(A.Width, B.Width);
}

bool CSRoadBridge_SameSettings(const FSettings& A, const FSettings& B)
{
	return CSRoadBridge_SameBits(A.Spacing, B.Spacing) && CSRoadBridge_SameBits(A.MinHeight, B.MinHeight) && CSRoadBridge_SameBits(A.Footprint, B.Footprint);
}

bool CSRoadBridge_SameSpans(const FSpans& A, const FSpans& B)
{
	return A.Count == B.Count && CSRoadBridge_SameBits(A.Length, B.Length) && CSRoadBridge_SameBits(A.Margin, B.Margin) && CSRoadBridge_SameBits(A.Span, B.Span);
}

template <typename T>
void CSRoadBridge_Erase(std::unordered_map<std::uint64_t, std::vector<T>>& Map, std::uint64_t Cell, const T& Item)
{
	const auto Found = Map.find(Cell);
	if (Found == Map.end()) return;
	std::vector<T>& List = Found->second;
	List.erase(std::remove(List.begin(), List.end(), Item), List.end());
	if (List.empty()) Map.erase(Found);
}

int CSRoadBridge_CellX(std::uint64_t Key) { return int(std::int32_t(std::uint32_t(Key >> 32))); }
int CSRoadBridge_CellZ(std::uint64_t Key) { return int(std::int32_t(std::uint32_t(Key))); }
}

struct FLayout::FState
{
	FSettings Settings = Clamped(FSettings());
	std::unordered_map<std::uint64_t, FLayoutRoad> Roads;
	// The obstruction test's 64 m cells: the roads listed in each (Build's NearbyRoads).
	std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> DeckCells;
	// The candidates by their 2 Footprint cell (road, candidate), for the islands; the roads with a candidate in each 64 m cell, for the
	// decks that change there.
	std::unordered_map<std::uint64_t, std::vector<std::pair<std::uint64_t, int>>> CandidateCells;
	std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> CandidateCells64;
	std::vector<FLayoutIsland> Islands;
	std::vector<int> FreeIslands;
	// Roads with spans not in an island: come, or changed.
	std::unordered_set<std::uint64_t> Loose;
	bool bForgotten = false;
	int Elevated = 0;
	int Piers = 0;
	int Skipped = 0;
	FLayoutStats Stats;

	bool Before(std::uint64_t A, std::uint64_t B) const
	{
		const FRoadIn& InA = Roads.find(A)->second.In;
		const FRoadIn& InB = Roads.find(B)->second.In;
		if (InA.Order != InB.Order) return InA.Order < InB.Order;
		return A < B;
	}

	// Its cells, spans and candidates from its deck and the settings; the ground kept only for the very same candidates.
	void Prepare(FLayoutRoad& Road, bool bKeepGround) const
	{
		Road.bListed = CSRoadBridge::DeckCells(Road.In.Deck, Settings, Road.Cells);
		FSpans Spans;
		const bool bSpans = Road.bListed && MakeSpans(Road.In.Deck, Settings, Spans);
		if (bKeepGround && bSpans && Road.bSpans && CSRoadBridge_SameSpans(Spans, Road.Spans)) return;
		Road.bSpans = bSpans;
		Road.Spans = bSpans ? Spans : FSpans();
		const int Count = bSpans ? Spans.Count * 5 : 0;
		Road.Tops.assign(Count, FPoint());
		Road.Directions.assign(Count, FPoint());
		Road.Ground.assign(Count, 0.0f);
		Road.Traced.assign(Count, 0);
		for (int C = 0; C < Count; ++C) Road.Tops[C] = Candidate(Road.In.Deck, Road.Spans, C / 5, C % 5, Road.Directions[C]);
	}

	void List(std::uint64_t Key, const FLayoutRoad& Road)
	{
		if (Road.bListed) for (int X = Road.Cells.X0; X <= Road.Cells.X1; ++X) for (int Z = Road.Cells.Z0; Z <= Road.Cells.Z1; ++Z) DeckCells[CellKey(X, Z)].push_back(Key);
		std::unordered_set<std::uint64_t> Cells64;
		for (int C = 0; C < int(Road.Tops.size()); ++C)
		{
			const FPoint Top = Road.Tops[C];
			CandidateCells[CellKey(PierCell(Top.X, Settings), PierCell(Top.Z, Settings))].push_back({Key, C});
			if (Cells64.insert(CellKey(Cell(Top.X), Cell(Top.Z))).second) CandidateCells64[CellKey(Cell(Top.X), Cell(Top.Z))].push_back(Key);
		}
	}

	void Unlist(std::uint64_t Key, const FLayoutRoad& Road)
	{
		if (Road.bListed) for (int X = Road.Cells.X0; X <= Road.Cells.X1; ++X) for (int Z = Road.Cells.Z0; Z <= Road.Cells.Z1; ++Z) CSRoadBridge_Erase(DeckCells, CellKey(X, Z), Key);
		std::unordered_set<std::uint64_t> Cells64;
		for (int C = 0; C < int(Road.Tops.size()); ++C)
		{
			const FPoint Top = Road.Tops[C];
			CSRoadBridge_Erase(CandidateCells, CellKey(PierCell(Top.X, Settings), PierCell(Top.Z, Settings)), std::pair<std::uint64_t, int>(Key, C));
			if (Cells64.insert(CellKey(Cell(Top.X), Cell(Top.Z))).second) CSRoadBridge_Erase(CandidateCells64, CellKey(Cell(Top.X), Cell(Top.Z)), Key);
		}
	}

	void Dirty(int Island)
	{
		if (Island >= 0 && Island < int(Islands.size()) && Islands[Island].bAlive) Islands[Island].bDirty = true;
	}

	// A deck listed in these cells came, changed or went: every island with a candidate in one of them is laid out again.
	void DirtyCells(const FCells& Cells)
	{
		auto Mark = [this](const std::vector<std::uint64_t>& Keys)
		{
			for (const std::uint64_t Key : Keys)
			{
				const auto Found = Roads.find(Key);
				if (Found != Roads.end()) Dirty(Found->second.Island);
			}
		};
		const std::int64_t Area = std::int64_t(Cells.X1 - Cells.X0 + 1) * std::int64_t(Cells.Z1 - Cells.Z0 + 1);
		if (Area <= 0) return;
		if (Area > std::int64_t(CandidateCells64.size()))
		{
			for (const auto& Pair : CandidateCells64)
			{
				const int X = CSRoadBridge_CellX(Pair.first), Z = CSRoadBridge_CellZ(Pair.first);
				if (X >= Cells.X0 && X <= Cells.X1 && Z >= Cells.Z0 && Z <= Cells.Z1) Mark(Pair.second);
			}
			return;
		}
		for (int X = Cells.X0; X <= Cells.X1; ++X) for (int Z = Cells.Z0; Z <= Cells.Z1; ++Z)
		{
			const auto Found = CandidateCells64.find(CellKey(X, Z));
			if (Found != CandidateCells64.end()) Mark(Found->second);
		}
	}

	// A road's piers gone (the road went, or has no spans now).
	void Detach(std::uint64_t Key, FLayoutRoad& Road, std::vector<FPierChange>* Out)
	{
		for (int I = 0; I < int(Road.Has.size()); ++I)
		{
			if (!Road.Has[I]) continue;
			if (Out) Out->push_back({Key, I, false, Road.Piers[I]});
			++Stats.PierChanges;
		}
		Piers -= Road.NumPiers;
		Skipped -= Road.Skipped;
		Road.Piers.clear();
		Road.Has.clear();
		Road.NumPiers = 0;
		Road.Skipped = 0;
	}

	// Whether two candidates may meet the duplicate test: within 2 Footprint (a little looser), in cells at most two apart.
	bool Close(FPoint A, FPoint B) const
	{
		const double DX = double(A.X) - double(B.X), DZ = double(A.Z) - double(B.Z);
		const double Reach = double(Settings.Footprint) * 2.0;
		return DX * DX + DZ * DZ < Reach * Reach * (1.0 + 1e-4) + 1e-6;
	}

	// The loose roads and those of dirty islands joined into islands again (with every clean island one of them reaches), each laid out.
	void Settle(const FGroundAt& GroundAt, std::vector<FPierChange>* Out)
	{
		std::vector<std::uint64_t> Seeds(Loose.begin(), Loose.end());
		std::vector<int> Dissolved;
		for (int I = 0; I < int(Islands.size()); ++I)
		{
			if (!Islands[I].bAlive || !Islands[I].bDirty) continue;
			Dissolved.push_back(I);
			for (const std::uint64_t Key : Islands[I].Roads)
			{
				const auto Found = Roads.find(Key);
				if (Found != Roads.end() && Found->second.bSpans) Seeds.push_back(Key);
			}
		}
		Loose.clear();
		bForgotten = false;
		if (Seeds.empty() && Dissolved.empty()) return;
		std::sort(Seeds.begin(), Seeds.end());
		Seeds.erase(std::unique(Seeds.begin(), Seeds.end()), Seeds.end());

		std::unordered_set<std::uint64_t> Visited;
		std::vector<std::vector<std::uint64_t>> Components;
		auto Pull = [&](int Island, std::vector<std::uint64_t>& Queue)
		{
			if (Island < 0 || Island >= int(Islands.size()) || !Islands[Island].bAlive || Islands[Island].bDirty) return;
			Islands[Island].bDirty = true;
			Dissolved.push_back(Island);
			for (const std::uint64_t Key : Islands[Island].Roads) if (Visited.insert(Key).second) Queue.push_back(Key);
		};
		for (const std::uint64_t Seed : Seeds)
		{
			if (!Visited.insert(Seed).second) continue;
			std::vector<std::uint64_t> Queue = {Seed};
			for (std::size_t Q = 0; Q < Queue.size(); ++Q)
			{
				const std::uint64_t Key = Queue[Q];
				const FLayoutRoad& Road = Roads.find(Key)->second;
				for (const FPoint Top : Road.Tops)
				{
					const int PX = PierCell(Top.X, Settings), PZ = PierCell(Top.Z, Settings);
					for (int X = PX - 2; X <= PX + 2; ++X) for (int Z = PZ - 2; Z <= PZ + 2; ++Z)
					{
						const auto Nearby = CandidateCells.find(CellKey(X, Z));
						if (Nearby == CandidateCells.end()) continue;
						for (const std::pair<std::uint64_t, int>& Item : Nearby->second)
						{
							if (Item.first == Key || Visited.count(Item.first)) continue;
							const FLayoutRoad& Other = Roads.find(Item.first)->second;
							if (!Close(Top, Other.Tops[Item.second])) continue;
							Visited.insert(Item.first);
							Queue.push_back(Item.first);
							Pull(Other.Island, Queue);
						}
					}
				}
			}
			Components.push_back(std::move(Queue));
		}
		for (const int I : Dissolved)
		{
			if (!Islands[I].bAlive) continue;
			for (const std::uint64_t Key : Islands[I].Roads)
			{
				const auto Found = Roads.find(Key);
				if (Found != Roads.end() && Found->second.Island == I) Found->second.Island = -1;
			}
			Islands[I] = FLayoutIsland();
			FreeIslands.push_back(I);
		}
		for (std::vector<std::uint64_t>& Component : Components)
		{
			std::sort(Component.begin(), Component.end(), [this](std::uint64_t A, std::uint64_t B) { return Before(A, B); });
			int Island = 0;
			if (!FreeIslands.empty())
			{
				Island = FreeIslands.back();
				FreeIslands.pop_back();
			}
			else
			{
				Island = int(Islands.size());
				Islands.emplace_back();
			}
			Islands[Island].Roads = std::move(Component);
			Islands[Island].bAlive = true;
			Islands[Island].bDirty = false;
			for (const std::uint64_t Key : Islands[Island].Roads) Roads.find(Key)->second.Island = Island;
			LayOut(Island, GroundAt, Out);
		}
	}

	// An island's roads in order, as Build lays them out: the piers of this island the only ones the duplicate test can meet.
	void LayOut(int Island, const FGroundAt& GroundAt, std::vector<FPierChange>* Out)
	{
		std::unordered_map<std::uint64_t, std::vector<FPoint>> Placed;
		for (const std::uint64_t Key : Islands[Island].Roads)
		{
			FLayoutRoad& Road = Roads.find(Key)->second;
			std::vector<FPier> NewPiers(Road.Spans.Count);
			std::vector<std::uint8_t> NewHas(Road.Spans.Count, 0);
			int NewCount = 0;
			const int NewSkipped = PlaceRoad(Settings, Road.Spans,
				[&Road](int I, int Shift, FPoint& Direction)
				{
					Direction = Road.Directions[I * 5 + Shift];
					return Road.Tops[I * 5 + Shift];
				},
				[&](FPoint Top, int I, int Shift)
				{
					const int C = I * 5 + Shift;
					if (Road.Traced[C])
					{
						++Stats.GroundHeld;
						return Road.Ground[C];
					}
					Road.Ground[C] = GroundAt ? GroundAt(Top) : 0.0f;
					Road.Traced[C] = 1;
					++Stats.GroundCalls;
					return Road.Ground[C];
				},
				[&](FPoint Top, float Ground)
				{
					const auto Nearby = DeckCells.find(CellKey(Cell(Top.X), Cell(Top.Z)));
					if (Nearby == DeckCells.end()) return false;
					for (const std::uint64_t Other : Nearby->second)
					{
						if (Other == Key) continue;
						const auto Found = Roads.find(Other);
						if (Found != Roads.end() && ObstructedBy(Top, Ground, Settings.Footprint * 0.71f, Found->second.In.Deck)) return true;
					}
					return false;
				},
				[&](FPoint Top) { return Duplicate(Top, Settings, Placed, [](const FPoint& Existing) { return Existing; }); },
				[&](int I, int, FPoint Top, FPoint Direction, float Ground)
				{
					Placed[CellKey(PierCell(Top.X, Settings), PierCell(Top.Z, Settings))].push_back(Top);
					NewPiers[I] = {Top, Direction, Ground, Road.In.Deck.Width, -1};
					NewHas[I] = 1;
					++NewCount;
				});
			const int Compared = std::max(int(Road.Has.size()), int(NewHas.size()));
			for (int I = 0; I < Compared; ++I)
			{
				const bool bOld = I < int(Road.Has.size()) && Road.Has[I];
				const bool bNew = I < int(NewHas.size()) && NewHas[I];
				if (!bOld && !bNew) continue;
				if (bOld && bNew && CSRoadBridge_SamePier(Road.Piers[I], NewPiers[I])) continue;
				if (Out) Out->push_back({Key, I, bNew, bNew ? NewPiers[I] : Road.Piers[I]});
				++Stats.PierChanges;
			}
			Piers += NewCount - Road.NumPiers;
			Skipped += NewSkipped - Road.Skipped;
			Road.Piers = std::move(NewPiers);
			Road.Has = std::move(NewHas);
			Road.NumPiers = NewCount;
			Road.Skipped = NewSkipped;
			++Stats.RoadsLaidOut;
		}
		++Stats.IslandsLaidOut;
	}

	void BeginCall()
	{
		Stats.Changed = Stats.Gone = Stats.IslandsLaidOut = Stats.RoadsLaidOut = Stats.GroundCalls = Stats.GroundHeld = Stats.PierChanges = 0;
		Stats.Milliseconds = 0;
	}

	void EndCall(std::chrono::steady_clock::time_point Start)
	{
		Stats.Roads = int(Roads.size());
		Stats.Elevated = Elevated;
		Stats.Piers = Piers;
		Stats.Skipped = Skipped;
		Stats.Islands = 0;
		Stats.LargestIsland = 0;
		for (const FLayoutIsland& Island : Islands)
		{
			if (!Island.bAlive) continue;
			++Stats.Islands;
			Stats.LargestIsland = std::max(Stats.LargestIsland, int(Island.Roads.size()));
		}
		Stats.Milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start).count();
	}
};

FLayout::FLayout() : State(std::make_unique<FState>()) {}
FLayout::~FLayout() = default;
FLayout::FLayout(FLayout&& Other) noexcept = default;
FLayout& FLayout::operator=(FLayout&& Other) noexcept = default;

void FLayout::Reset()
{
	const FSettings Settings = State ? State->Settings : Clamped(FSettings());
	State = std::make_unique<FState>();
	State->Settings = Settings;
}

void FLayout::SetSettings(const FSettings& Settings, const FGroundAt& GroundAt, std::vector<FPierChange>* OutChanges)
{
	const FSettings Next = Clamped(Settings);
	if (CSRoadBridge_SameSettings(Next, State->Settings)) return;
	const auto Start = std::chrono::steady_clock::now();
	State->BeginCall();
	// The candidates stand where they stood unless the spacing changed; the cells follow the footprint.
	const bool bSameSpacing = CSRoadBridge_SameBits(Next.Spacing, State->Settings.Spacing);
	State->Settings = Next;
	State->DeckCells.clear();
	State->CandidateCells.clear();
	State->CandidateCells64.clear();
	for (auto& Pair : State->Roads)
	{
		FLayoutRoad& Road = Pair.second;
		State->Prepare(Road, bSameSpacing);
		State->List(Pair.first, Road);
		Road.Island = -1;
		if (Road.bSpans) State->Loose.insert(Pair.first);
		else State->Detach(Pair.first, Road, OutChanges);
	}
	State->Islands.clear();
	State->FreeIslands.clear();
	State->Settle(GroundAt, OutChanges);
	State->EndCall(Start);
}

void FLayout::Update(std::vector<FRoadIn>&& Changed, const std::vector<std::uint64_t>& Gone, const FGroundAt& GroundAt, std::vector<FPierChange>* OutChanges)
{
	const auto Start = std::chrono::steady_clock::now();
	FState& S = *State;
	S.BeginCall();
	for (const std::uint64_t Key : Gone)
	{
		const auto Found = S.Roads.find(Key);
		if (Found == S.Roads.end()) continue;
		FLayoutRoad& Road = Found->second;
		++S.Stats.Gone;
		S.Unlist(Key, Road);
		if (Road.bListed) S.DirtyCells(Road.Cells);
		S.Dirty(Road.Island);
		S.Detach(Key, Road, OutChanges);
		S.Loose.erase(Key);
		if (Road.In.Deck.bElevated) --S.Elevated;
		S.Roads.erase(Found);
	}
	for (FRoadIn& In : Changed)
	{
		auto Found = S.Roads.find(In.Key);
		if (Found != S.Roads.end() && Found->second.In.Source == In.Source) continue;
		++S.Stats.Changed;
		if (Found == S.Roads.end()) Found = S.Roads.emplace(In.Key, FLayoutRoad()).first;
		else
		{
			FLayoutRoad& Old = Found->second;
			S.Unlist(In.Key, Old);
			if (Old.bListed) S.DirtyCells(Old.Cells);
			S.Dirty(Old.Island);
			if (Old.In.Deck.bElevated) --S.Elevated;
		}
		FLayoutRoad& Road = Found->second;
		const std::uint64_t Key = In.Key;
		Road.In = std::move(In);
		if (Road.In.Deck.bElevated) ++S.Elevated;
		S.Prepare(Road, false);
		S.List(Key, Road);
		if (Road.bListed) S.DirtyCells(Road.Cells);
		if (Road.bSpans) S.Loose.insert(Key);
		else
		{
			S.Detach(Key, Road, OutChanges);
			S.Loose.erase(Key);
		}
	}
	S.Settle(GroundAt, OutChanges);
	S.EndCall(Start);
}

void FLayout::Replace(std::vector<FRoadIn>&& Roads, const FGroundAt& GroundAt, std::vector<FPierChange>* OutChanges)
{
	std::unordered_set<std::uint64_t> Kept;
	Kept.reserve(Roads.size());
	for (const FRoadIn& In : Roads) Kept.insert(In.Key);
	std::vector<std::uint64_t> Gone;
	for (const auto& Pair : State->Roads) if (!Kept.count(Pair.first)) Gone.push_back(Pair.first);
	std::sort(Gone.begin(), Gone.end());
	Update(std::move(Roads), Gone, GroundAt, OutChanges);
}

bool FLayout::Holds(std::uint64_t Key, const std::vector<std::uint32_t>& Source) const
{
	const auto Found = State->Roads.find(Key);
	return Found != State->Roads.end() && Found->second.In.Source == Source;
}

void FLayout::ForgetGround(float MinX, float MinZ, float MaxX, float MaxZ)
{
	for (auto& Pair : State->Roads)
	{
		FLayoutRoad& Road = Pair.second;
		bool bForgot = false;
		for (int C = 0; C < int(Road.Tops.size()); ++C)
		{
			const FPoint Top = Road.Tops[C];
			if (!Road.Traced[C] || Top.X < MinX || Top.X > MaxX || Top.Z < MinZ || Top.Z > MaxZ) continue;
			Road.Traced[C] = 0;
			bForgot = true;
		}
		if (!bForgot) continue;
		State->bForgotten = true;
		if (Road.Island >= 0) State->Dirty(Road.Island);
		else State->Loose.insert(Pair.first);
	}
}

void FLayout::ForgetGround()
{
	for (auto& Pair : State->Roads) std::fill(Pair.second.Traced.begin(), Pair.second.Traced.end(), std::uint8_t(0));
	for (FLayoutIsland& Island : State->Islands) if (Island.bAlive) Island.bDirty = true;
	State->bForgotten = !State->Roads.empty();
}

bool FLayout::HasForgotten() const
{
	return State->bForgotten;
}

const FSettings& FLayout::GetSettings() const
{
	return State->Settings;
}

std::vector<std::uint64_t> FLayout::Keys() const
{
	std::vector<std::uint64_t> Out;
	Out.reserve(State->Roads.size());
	for (const auto& Pair : State->Roads) Out.push_back(Pair.first);
	return Out;
}

int FLayout::NumRoads() const
{
	return int(State->Roads.size());
}

int FLayout::NumPiers() const
{
	return State->Piers;
}

int FLayout::NumSkipped() const
{
	return State->Skipped;
}

const FLayoutStats& FLayout::GetStats() const
{
	return State->Stats;
}

void FLayout::ForEachPier(const std::function<void(std::uint64_t Key, int Span, const FPier& Pier)>& Visit) const
{
	for (const auto& Pair : State->Roads)
	{
		const FLayoutRoad& Road = Pair.second;
		for (int I = 0; I < int(Road.Has.size()); ++I) if (Road.Has[I]) Visit(Pair.first, I, Road.Piers[I]);
	}
}

std::vector<std::uint64_t> FLayout::RoadsInOrder() const
{
	std::vector<std::uint64_t> Keys;
	Keys.reserve(State->Roads.size());
	for (const auto& Pair : State->Roads) Keys.push_back(Pair.first);
	std::sort(Keys.begin(), Keys.end(), [this](std::uint64_t A, std::uint64_t B) { return State->Before(A, B); });
	return Keys;
}

std::vector<FDeck> FLayout::DecksInOrder() const
{
	std::vector<FDeck> Decks;
	for (const std::uint64_t Key : RoadsInOrder()) Decks.push_back(State->Roads.find(Key)->second.In.Deck);
	return Decks;
}

std::vector<FPier> FLayout::PiersInOrder() const
{
	std::vector<FPier> Piers;
	const std::vector<std::uint64_t> Keys = RoadsInOrder();
	for (int R = 0; R < int(Keys.size()); ++R)
	{
		const FLayoutRoad& Road = State->Roads.find(Keys[R])->second;
		for (int I = 0; I < int(Road.Has.size()); ++I)
		{
			if (!Road.Has[I]) continue;
			FPier Pier = Road.Piers[I];
			Pier.Road = R;
			Piers.push_back(Pier);
		}
	}
	return Piers;
}

std::vector<std::vector<std::uint64_t>> FLayout::Islands() const
{
	std::vector<std::vector<std::uint64_t>> Out;
	for (const FLayoutIsland& Island : State->Islands) if (Island.bAlive && !Island.Roads.empty()) Out.push_back(Island.Roads);
	std::sort(Out.begin(), Out.end(), [this](const std::vector<std::uint64_t>& A, const std::vector<std::uint64_t>& B) { return State->Before(A.front(), B.front()); });
	return Out;
}
}
