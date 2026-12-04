#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Containers/Ticker.h"
#include "CSRoadBridgePiers.h"
#include "CSRoadBridgePlacement.h"
#include "CSRoadGpuGeometry.h"
#include "CSRoadGraph.h"
#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkContent.h"
#include "CSRoadNetworkFile.h"
#include "CSRoadNetworkPreview.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Math/RandomStream.h"
#include "Misc/Paths.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

#include <limits>
#include <map>
#include <set>

// CityEditGpu C3 P6 (CSRoadBridgePlacement.h, CSRoadBridgePiers.h): the bridge piers laid out island by island against Build laying out every
// road at once, pier for pier. Bridge.IslandsLegacy holds Build's steps, BuildPreview's deck and its instances to frozen copies of what they
// were; the others edit networks at random or on purpose (islands joined and split, a deck below dirtying an island it is not in, the order,
// the ground asked once, settings, decks that are not sound), follow a road map's mirror (records made here as the map writes them) and
// write a real instanced component. Bridge.IslandsPalmsland: Palmsland's decks from its GPU geometry, laid out both ways, and what the road
// map's decks (their deck row's bottom with them) change against the build's. Bridge.IslandsNetwork: a road network laying them out so
// (CSRoad.BridgeIslands 1, CSRoadNetworkPreview.h) while a viaduct is dragged and once edits settle.

// What Build, BuildPreview's deck and its instances were on 11-30, before CityEditGpu C3 P6 cut them into shared steps.
namespace CSRoadBridgeIslandTests_Legacy
{
using CSRoadBridge::Distance;
using CSRoadBridge::FDeck;
using CSRoadBridge::FPier;
using CSRoadBridge::FPoint;
using CSRoadBridge::FSettings;
using CSRoadBridge::ObstructedBy;
using CSRoadBridge::Sample;

template <typename TGround>
std::vector<FPier> Build(const std::vector<FDeck>& Decks, FSettings Settings, TGround GroundAt, int& Skipped)
{
	std::vector<FPier> Result;
	Skipped = 0;
	Settings.Spacing = std::isfinite(Settings.Spacing) ? std::clamp(Settings.Spacing, 8.0f, 100.0f) : 30.0f;
	Settings.MinHeight = std::isfinite(Settings.MinHeight) ? std::max(1.0f, Settings.MinHeight) : 3.0f;
	Settings.Footprint = std::isfinite(Settings.Footprint) ? std::clamp(Settings.Footprint, 0.5f, 10.0f) : 3.0f;
	// Query only nearby roads; a city snapshot can contain thousands of sampled edges.
	std::unordered_map<std::uint64_t, std::vector<int>> NearbyRoads;
	std::unordered_map<std::uint64_t, std::vector<int>> NearbyPiers;
	auto Key = [](int X, int Z) { return (std::uint64_t(std::uint32_t(X)) << 32) | std::uint32_t(Z); };
	auto Cell = [](float Value) { return int(std::floor(Value / 64.0f)); };
	auto PierCell = [Settings](float Value) { return int(std::floor(Value / (Settings.Footprint * 2))); };
	for (int R = 0; R < int(Decks.size()); ++R)
	{
		const FDeck& Deck = Decks[R];
		if (Deck.Points.empty()) continue;
		float MinX = Deck.Points[0].X, MaxX = MinX, MinZ = Deck.Points[0].Z, MaxZ = MinZ;
		for (FPoint P : Deck.Points)
		{
			MinX = std::min(MinX, P.X);
			MaxX = std::max(MaxX, P.X);
			MinZ = std::min(MinZ, P.Z);
			MaxZ = std::max(MaxZ, P.Z);
		}
		const float Radius = Deck.Width * 0.5f + Settings.Footprint * 0.71f + 1;
		for (int X = Cell(MinX - Radius); X <= Cell(MaxX + Radius); ++X) for (int Z = Cell(MinZ - Radius); Z <= Cell(MaxZ + Radius); ++Z) NearbyRoads[Key(X, Z)].push_back(R);
	}
	for (int R = 0; R < int(Decks.size()); ++R)
	{
		const FDeck& Deck = Decks[R];
		if (!Deck.bElevated || Deck.Points.size() < 2) continue;
		float Length = 0;
		for (int I = 1; I < int(Deck.Points.size()); ++I) Length += Distance(Deck.Points[I - 1], Deck.Points[I]);
		// Keep foundations away from the road's junction surfaces and ramp ends.
		const float Margin = std::max(5.0f, Deck.Width * 0.5f);
		if (!std::isfinite(Length) || Length < 2 * Margin) continue;
		const int Count = std::max(1, int(std::ceil((Length - 2 * Margin) / Settings.Spacing)));
		const float Span = (Length - 2 * Margin) / Count;
		for (int I = 0; I < Count; ++I)
		{
			bool bPlaced = false;
			for (float Shift : {0.0f, -0.25f, 0.25f, -0.45f, 0.45f})
			{
				FPoint Direction;
				FPoint Top = Sample(Deck, Margin + (I + 0.5f + Shift) * Span, Direction);
				Top.Y += Deck.Bottom;
				const float Ground = GroundAt(Top);
				if (!std::isfinite(Ground) || !std::isfinite(Top.Y) || Top.Y - Ground < Settings.MinHeight) continue;
				bool bObstructed = false;
				const auto Nearby = NearbyRoads.find(Key(Cell(Top.X), Cell(Top.Z)));
				if (Nearby != NearbyRoads.end()) for (int Other : Nearby->second) if (Other != R && ObstructedBy(Top, Ground, Settings.Footprint * 0.71f, Decks[Other])) bObstructed = true;
				if (bObstructed) continue;
				bool bDuplicate = false;
				const int PX = PierCell(Top.X), PZ = PierCell(Top.Z);
				for (int X = PX - 1; X <= PX + 1; ++X) for (int Z = PZ - 1; Z <= PZ + 1; ++Z)
				{
					const auto NearbyPier = NearbyPiers.find(Key(X, Z));
					if (NearbyPier == NearbyPiers.end()) continue;
					for (int Index : NearbyPier->second)
					{
						const FPier& Existing = Result[Index];
						const float DX = Top.X - Existing.Top.X, DZ = Top.Z - Existing.Top.Z;
						if (DX * DX + DZ * DZ < Settings.Footprint * Settings.Footprint * 4) bDuplicate = true;
					}
				}
				if (bDuplicate) continue;
				NearbyPiers[Key(PX, PZ)].push_back(int(Result.size()));
				Result.push_back({Top, Direction, Ground, Deck.Width, R});
				bPlaced = true;
				break;
			}
			if (!bPlaced) ++Skipped;
		}
	}
	return Result;
}

// BuildPreview's deck of a road (CSRoadNetworkPreview.cpp).
FDeck Deck(const CSRoad::FRoadInstance& Road, const CSRoad::EdgeGeometry& Edge)
{
	using namespace CSRoad;
	FDeck Deck;
	const NetCompositionData& Composition = Road.EdgeComposition->Data;
	Deck.Width = Composition.m_Width;
	Deck.Bottom = FMath::Min(-0.35f, Composition.m_HeightRange.min);
	Deck.bElevated = (Composition.m_Flags.m_General & (CompositionFlags_General_Elevated | CompositionFlags_General_Tunnel)) == CompositionFlags_General_Elevated;
	for (const Segment* Part : {&Edge.m_Start, &Edge.m_End})
	{
		const Bezier4x3 Center = MathUtils::Lerp(Part->m_Left, Part->m_Right, 0.5f);
		for (int32 I = 0; I <= 64; ++I)
		{
			const float3 Point = MathUtils::Position(Center, I / 64.0f);
			Deck.Points.push_back({Point.x, Point.y, Point.z});
		}
	}
	return Deck;
}

// BuildPreview's instances of a pier.
void Instances(const FPier& Pier, float ColumnWidth, float Footprint, TArray<FTransform>& Instances)
{
	const FVector Top = FVector(Pier.Top.X, -Pier.Top.Z, Pier.Top.Y) * 100.0;
	const float Height = Pier.Top.Y - Pier.Ground;
	const FQuat Rotation = FRotator(0, FMath::RadiansToDegrees(FMath::Atan2(-Pier.Direction.Z, Pier.Direction.X)), 0).Quaternion();
	const float CapHeight = 0.7f;
	const float ColumnHeight = Height - CapHeight;
	Instances.Emplace(Rotation, FVector(Top.X, Top.Y, (Pier.Ground + ColumnHeight * 0.5f) * 100), FVector(ColumnWidth, ColumnWidth, ColumnHeight));
	Instances.Emplace(Rotation, Top - FVector(0, 0, CapHeight * 50), FVector(ColumnWidth * 1.4f, FMath::Max(ColumnWidth, Pier.Width * 0.8f), CapHeight));
	// The footing is embedded 0.35 m, with 0.15 m visible above the sampled ground.
	Instances.Emplace(Rotation, FVector(Top.X, Top.Y, Pier.Ground * 100 - 10), FVector(Footprint, Footprint, 0.5));
}
}

namespace CSRoadBridgeIslandTests
{
using namespace CSRoadBridge;

bool SameBits(float A, float B)
{
	return FMemory::Memcmp(&A, &B, sizeof(float)) == 0;
}

bool SameBits(double A, double B)
{
	return FMemory::Memcmp(&A, &B, sizeof(double)) == 0;
}

bool SamePoint(const FPoint& A, const FPoint& B)
{
	return SameBits(A.X, B.X) && SameBits(A.Y, B.Y) && SameBits(A.Z, B.Z);
}

bool SamePier(const FPier& A, const FPier& B, bool bRoad)
{
	return SamePoint(A.Top, B.Top) && SamePoint(A.Direction, B.Direction) && SameBits(A.Ground, B.Ground) && SameBits(A.Width, B.Width) && (!bRoad || A.Road == B.Road);
}

// How many piers two lists differ in, place by place.
int32 Differences(const std::vector<FPier>& A, const std::vector<FPier>& B)
{
	int32 Out = FMath::Abs(int32(A.size()) - int32(B.size()));
	for (std::size_t I = 0; I < std::min(A.size(), B.size()); ++I) Out += SamePier(A[I], B[I], true) ? 0 : 1;
	return Out;
}

bool SameTransform(const FTransform& A, const FTransform& B)
{
	const FQuat QA = A.GetRotation(), QB = B.GetRotation();
	const FVector TA = A.GetTranslation(), TB = B.GetTranslation();
	const FVector SA = A.GetScale3D(), SB = B.GetScale3D();
	return SameBits(QA.X, QB.X) && SameBits(QA.Y, QB.Y) && SameBits(QA.Z, QB.Z) && SameBits(QA.W, QB.W) && SameBits(TA.X, TB.X) && SameBits(TA.Y, TB.Y) && SameBits(TA.Z, TB.Z)
		&& SameBits(SA.X, SB.X) && SameBits(SA.Y, SB.Y) && SameBits(SA.Z, SB.Z);
}

// A random float in [Min, Max) (FRandomStream's is a double).
float Rand(const FRandomStream& Random, float Min, float Max)
{
	return float(Random.FRandRange(Min, Max));
}

// The ground the networks here stand on: rolling, with blocks standing up where a trace would hit a building.
float Ground(FPoint Point)
{
	float Height = 0.6f * std::sin(Point.X / 37.0f) + 0.4f * std::cos(Point.Z / 23.0f);
	if (std::fmod(std::fabs(Point.X), 90.0f) < 12.0f && std::fmod(std::fabs(Point.Z), 70.0f) < 10.0f) Height = 9.0f;
	return Height;
}

// A polyline deck from Start along Heading (radians from +x towards +z), Length long, turning by Turn over its length, at Height rising by Rise.
FDeck MakeDeck(FPoint Start, float Heading, float Length, float Turn, float Height, float Rise, int32 NumPoints, float Width, float Bottom, bool bElevated)
{
	FDeck Deck;
	Deck.Width = Width;
	Deck.Bottom = Bottom;
	Deck.bElevated = bElevated;
	NumPoints = FMath::Max(NumPoints, 2);
	const float Step = Length / float(NumPoints - 1);
	float Angle = Heading;
	FPoint At = Start;
	for (int32 I = 0; I < NumPoints; ++I)
	{
		Deck.Points.push_back({At.X, Height + Rise * float(I) / float(NumPoints - 1), At.Z});
		Angle += Turn / float(NumPoints - 1);
		At.X += std::cos(Angle) * Step;
		At.Z += std::sin(Angle) * Step;
	}
	return Deck;
}

FDeck Moved(FDeck Deck, float DX, float DY, float DZ)
{
	for (FPoint& Point : Deck.Points)
	{
		Point.X += DX;
		Point.Y += DY;
		Point.Z += DZ;
	}
	return Deck;
}

void AddWord(std::vector<std::uint32_t>& Out, float Value)
{
	std::uint32_t Word = 0;
	FMemory::Memcpy(&Word, &Value, sizeof(Word));
	Out.push_back(Word);
}

// A road as the layout takes it: its source every word of its deck (and Salt), its order its first, last and two middle points (as a road's
// centre curve gives A, D, B and C).
FRoadIn Road(std::uint64_t Key, FDeck Deck, std::uint32_t Salt = 0)
{
	FRoadIn In;
	In.Key = Key;
	In.Source.push_back(Salt);
	AddWord(In.Source, Deck.Width);
	AddWord(In.Source, Deck.Bottom);
	In.Source.push_back(Deck.bElevated ? 1u : 0u);
	for (const FPoint& Point : Deck.Points)
	{
		AddWord(In.Source, Point.X);
		AddWord(In.Source, Point.Y);
		AddWord(In.Source, Point.Z);
	}
	const std::size_t N = Deck.Points.size();
	if (N > 0)
	{
		const FPoint Points[4] = {Deck.Points.front(), Deck.Points.back(), Deck.Points[N / 3], Deck.Points[(2 * N) / 3 < N ? (2 * N) / 3 : N - 1]};
		int32 Next = 0;
		for (const FPoint& Point : Points)
		{
			In.Order[Next++] = OrderWord(Point.X);
			In.Order[Next++] = OrderWord(Point.Y);
			In.Order[Next++] = OrderWord(Point.Z);
		}
	}
	In.Deck = std::move(Deck);
	return In;
}

struct FNet
{
	std::map<std::uint64_t, FRoadIn> Roads;
	std::uint64_t NextKey = 1;
};

FRoadIn RandomRoad(FRandomStream& Random, std::uint64_t Key, float Area)
{
	const int32 Kind = Random.RandRange(0, 9);
	const FPoint Start{Rand(Random, -Area, Area), 0.0f, Rand(Random, -Area, Area)};
	const float Heading = Rand(Random, 0.0f, 6.2831853f);
	const int32 NumPoints = Random.RandRange(2, 9);
	if (Kind <= 4)
	{
		// Elevated: a viaduct, or a ramp too short to stand on.
		const float Length = Kind == 4 ? Rand(Random, 6.0f, 25.0f) : Rand(Random, 40.0f, 170.0f);
		return Road(Key, MakeDeck(Start, Heading, Length, Rand(Random, -1.2f, 1.2f), Rand(Random, 5.0f, 22.0f), Rand(Random, -3.0f, 3.0f), NumPoints, Rand(Random, 6.0f, 26.0f),
			-Rand(Random, 0.35f, 2.0f), true));
	}
	if (Kind <= 8)
	{
		// On the ground (some wide enough to reach past two footprints), or a tunnel below it.
		const float Height = Kind == 8 ? -8.0f : 0.2f;
		return Road(Key, MakeDeck(Start, Heading, Rand(Random, 60.0f, 260.0f), Rand(Random, -0.6f, 0.6f), Height, 0.0f, NumPoints, Rand(Random, 6.0f, 40.0f), -0.35f, false));
	}
	// Raised, but not elevated: no piers of its own, in the way of others'.
	return Road(Key, MakeDeck(Start, Heading, Rand(Random, 30.0f, 120.0f), 0.0f, Rand(Random, 2.0f, 8.0f), 0.0f, NumPoints, Rand(Random, 6.0f, 20.0f), -0.35f, false));
}

FSettings RandomSettings(FRandomStream& Random)
{
	FSettings Settings;
	Settings.Spacing = Rand(Random, 10.0f, 40.0f);
	Settings.MinHeight = Rand(Random, 1.5f, 5.0f);
	Settings.Footprint = Rand(Random, 1.0f, 7.0f);
	return Settings;
}

// The piers held, by road and span.
using FHeld = std::map<std::pair<std::uint64_t, int>, FPier>;

void ApplyChanges(FHeld& Held, const std::vector<FPierChange>& Changes)
{
	for (const FPierChange& Change : Changes)
	{
		if (Change.bHas) Held[{Change.Key, Change.Span}] = Change.Pier;
		else Held.erase({Change.Key, Change.Span});
	}
}

FHeld HeldBy(const FLayout& Layout)
{
	FHeld Out;
	Layout.ForEachPier([&Out](std::uint64_t Key, int Span, const FPier& Pier) { Out[{Key, Span}] = Pier; });
	return Out;
}

bool SameHeld(const FHeld& A, const FHeld& B)
{
	if (A.size() != B.size()) return false;
	for (auto ItA = A.begin(), ItB = B.begin(); ItA != A.end(); ++ItA, ++ItB) if (ItA->first != ItB->first || !SamePier(ItA->second, ItB->second, false)) return false;
	return true;
}

FLayout::FGroundAt GroundAt()
{
	return [](FPoint Point) { return Ground(Point); };
}

// The layout against Build of the same decks in the same order on the same ground: what differs (piers, then the places skipped), 0 when
// nothing does.
int32 Differences(const FLayout& Layout, const FSettings& Settings, const FLayout::FGroundAt& At, int32* OutPiers = nullptr)
{
	int Skipped = 0;
	const std::vector<FPier> Whole = Build(Layout.DecksInOrder(), Settings, At, Skipped);
	const int32 Piers = Differences(Whole, Layout.PiersInOrder());
	if (OutPiers) *OutPiers = int32(Whole.size());
	return Piers + (Skipped == Layout.NumSkipped() ? 0 : 1);
}

int32 Differences(const FLayout& Layout, const FSettings& Settings)
{
	return Differences(Layout, Settings, GroundAt());
}

bool Before(const FNet& Net, std::uint64_t A, std::uint64_t B)
{
	const FRoadIn& InA = Net.Roads.at(A);
	const FRoadIn& InB = Net.Roads.at(B);
	if (InA.Order != InB.Order) return InA.Order < InB.Order;
	return A < B;
}

// The islands as a brute force joins them: every pair of roads, every pair of their candidates, the layout's own test (within 2 Footprint and
// a little, at most two cells of 2 Footprint apart). Each in the layout's order, the islands by their first road.
std::vector<std::vector<std::uint64_t>> Islands(const FNet& Net, FSettings Settings)
{
	Settings = Clamped(Settings);
	struct FRoadTops
	{
		std::uint64_t Key = 0;
		std::vector<FPoint> Tops;
		float MinX = 0, MaxX = 0, MinZ = 0, MaxZ = 0;
	};
	std::vector<FRoadTops> Roads;
	for (const auto& Pair : Net.Roads)
	{
		FCells Cells;
		FSpans Spans;
		if (!DeckCells(Pair.second.Deck, Settings, Cells) || !MakeSpans(Pair.second.Deck, Settings, Spans)) continue;
		FRoadTops Item;
		Item.Key = Pair.first;
		for (int32 C = 0; C < Spans.Count * 5; ++C)
		{
			FPoint Direction;
			Item.Tops.push_back(Candidate(Pair.second.Deck, Spans, C / 5, C % 5, Direction));
		}
		Item.MinX = Item.MaxX = Item.Tops[0].X;
		Item.MinZ = Item.MaxZ = Item.Tops[0].Z;
		for (const FPoint& Top : Item.Tops)
		{
			Item.MinX = std::min(Item.MinX, Top.X);
			Item.MaxX = std::max(Item.MaxX, Top.X);
			Item.MinZ = std::min(Item.MinZ, Top.Z);
			Item.MaxZ = std::max(Item.MaxZ, Top.Z);
		}
		Roads.push_back(std::move(Item));
	}
	std::vector<int32> Parent(Roads.size());
	for (int32 I = 0; I < int32(Roads.size()); ++I) Parent[I] = I;
	auto Find = [&Parent](int32 I)
	{
		while (Parent[I] != I) I = Parent[I] = Parent[Parent[I]];
		return I;
	};
	const double Reach = double(Settings.Footprint) * 2.0;
	const float Gap = Settings.Footprint * 6.0f + 1.0f;
	for (int32 I = 0; I < int32(Roads.size()); ++I) for (int32 J = I + 1; J < int32(Roads.size()); ++J)
	{
		const FRoadTops& A = Roads[I];
		const FRoadTops& B = Roads[J];
		if (A.MinX - Gap > B.MaxX || B.MinX - Gap > A.MaxX || A.MinZ - Gap > B.MaxZ || B.MinZ - Gap > A.MaxZ) continue;
		bool bNear = false;
		for (const FPoint& P : A.Tops)
		{
			for (const FPoint& Q : B.Tops)
			{
				if (FMath::Abs(PierCell(P.X, Settings) - PierCell(Q.X, Settings)) > 2 || FMath::Abs(PierCell(P.Z, Settings) - PierCell(Q.Z, Settings)) > 2) continue;
				const double DX = double(P.X) - double(Q.X), DZ = double(P.Z) - double(Q.Z);
				if (DX * DX + DZ * DZ < Reach * Reach * (1.0 + 1e-4) + 1e-6) bNear = true;
				if (bNear) break;
			}
			if (bNear) break;
		}
		if (bNear) Parent[Find(I)] = Find(J);
	}
	std::map<int32, std::vector<std::uint64_t>> ByRoot;
	for (int32 I = 0; I < int32(Roads.size()); ++I) ByRoot[Find(I)].push_back(Roads[I].Key);
	std::vector<std::vector<std::uint64_t>> Out;
	for (auto& Pair : ByRoot)
	{
		std::sort(Pair.second.begin(), Pair.second.end(), [&Net](std::uint64_t A, std::uint64_t B) { return Before(Net, A, B); });
		Out.push_back(Pair.second);
	}
	std::sort(Out.begin(), Out.end(), [&Net](const std::vector<std::uint64_t>& A, const std::vector<std::uint64_t>& B) { return Before(Net, A.front(), B.front()); });
	return Out;
}

// One random edit of Net, what came or changed and what went.
void RandomEdit(FRandomStream& Random, FNet& Net, float Area, std::vector<FRoadIn>& OutChanged, std::vector<std::uint64_t>& OutGone)
{
	auto Pick = [&Random, &Net]()
	{
		auto It = Net.Roads.begin();
		std::advance(It, Random.RandRange(0, int32(Net.Roads.size()) - 1));
		return It->first;
	};
	int32 Op = Random.RandRange(0, 9);
	if (Net.Roads.empty()) Op = 1;
	const std::uint64_t Key = Op == 1 ? 0 : Pick();
	const std::uint32_t Salt = std::uint32_t(Random.RandRange(1, 1 << 20));
	switch (Op)
	{
	case 0:
	{
		// Moved, its key kept or a new one.
		const FDeck Deck = Moved(Net.Roads.at(Key).Deck, Rand(Random, -9.0f, 9.0f), Rand(Random, -1.5f, 1.5f), Rand(Random, -9.0f, 9.0f));
		if (Random.FRand() < 0.5f) OutChanged.push_back(Road(Key, Deck, Salt));
		else
		{
			OutGone.push_back(Key);
			OutChanged.push_back(Road(Net.NextKey++, Deck, Salt));
		}
		break;
	}
	case 1:
		OutChanged.push_back(RandomRoad(Random, Net.NextKey++, Area));
		break;
	case 2:
		OutGone.push_back(Key);
		break;
	case 3:
	{
		FDeck Deck = Net.Roads.at(Key).Deck;
		Deck.bElevated = !Deck.bElevated;
		OutChanged.push_back(Road(Key, Deck, Salt));
		break;
	}
	case 4:
	{
		FDeck Deck = Net.Roads.at(Key).Deck;
		Deck.Width *= Rand(Random, 0.5f, 2.0f);
		OutChanged.push_back(Road(Key, Deck, Salt));
		break;
	}
	case 5:
	{
		// Split in two at a point between its ends.
		const FDeck& Deck = Net.Roads.at(Key).Deck;
		if (Deck.Points.size() < 3) break;
		const std::size_t Middle = Deck.Points.size() / 2;
		FDeck First = Deck, Second = Deck;
		First.Points.assign(Deck.Points.begin(), Deck.Points.begin() + Middle + 1);
		Second.Points.assign(Deck.Points.begin() + Middle, Deck.Points.end());
		OutGone.push_back(Key);
		OutChanged.push_back(Road(Net.NextKey++, First, Salt));
		OutChanged.push_back(Road(Net.NextKey++, Second, Salt));
		break;
	}
	case 6:
		// A copy on top of it.
		OutChanged.push_back(Road(Net.NextKey++, Net.Roads.at(Key).Deck, Salt));
		break;
	case 7:
		// Sent again as it is.
		OutChanged.push_back(Net.Roads.at(Key));
		break;
	case 8:
		OutChanged.push_back(Road(Key, Moved(Net.Roads.at(Key).Deck, 0.0f, Rand(Random, -4.0f, 4.0f), 0.0f), Salt));
		break;
	default:
	{
		// A neighbour beside it, 2-8 m off to one side.
		const FDeck& Deck = Net.Roads.at(Key).Deck;
		if (Deck.Points.size() < 2) break;
		const FPoint A = Deck.Points.front(), B = Deck.Points.back();
		const float Length = FMath::Max(std::sqrt((B.X - A.X) * (B.X - A.X) + (B.Z - A.Z) * (B.Z - A.Z)), 0.001f);
		const float Off = Rand(Random, 2.0f, 8.0f) * (Random.FRand() < 0.5f ? -1.0f : 1.0f);
		OutChanged.push_back(Road(Net.NextKey++, Moved(Deck, -(B.Z - A.Z) / Length * Off, 0.0f, (B.X - A.X) / Length * Off), Salt));
		break;
	}
	}
	for (const std::uint64_t Gone : OutGone) Net.Roads.erase(Gone);
	for (const FRoadIn& In : OutChanged) Net.Roads[In.Key] = In;
}

std::vector<FRoadIn> AllRoads(const FNet& Net)
{
	std::vector<FRoadIn> Out;
	for (const auto& Pair : Net.Roads) Out.push_back(Pair.second);
	return Out;
}

// --- The road map's records, made here as its write pass makes them (CSRoadMap.usf, RoadMapWriteCS; CSRoadMapGpu.cpp, the frame). ---

CSRoad::Bezier4x3 Line(const CSRoad::float3& A, const CSRoad::float3& B)
{
	return CSRoad::Bezier4x3(A, A + (B - A) * (1.0f / 3.0f), A + (B - A) * (2.0f / 3.0f), B);
}

// A straight road for the map: its centre from A to B, its two halves' edges half its width either side, its deck's bottom (the build's
// metres below the road, as its deck row holds it).
struct FSynthetic
{
	std::uint64_t Key = 0;
	CSRoad::Bezier4x3 Curves[5];
	float Width = 8.0f;
	bool bElevated = false;
	std::uint32_t Prefab = 0;
	float Bottom = -0.35f;
};

FSynthetic Synthetic(std::uint64_t Key, const CSRoad::float3& A, const CSRoad::float3& B, float Width, bool bElevated)
{
	FSynthetic Out;
	Out.Key = Key;
	Out.Width = Width;
	Out.bElevated = bElevated;
	const float Length = FMath::Max(std::sqrt((B.x - A.x) * (B.x - A.x) + (B.z - A.z) * (B.z - A.z)), 0.001f);
	const CSRoad::float3 Side((A.z - B.z) / Length * Width * 0.5f, 0.0f, (B.x - A.x) / Length * Width * 0.5f);
	const CSRoad::float3 Middle = (A + B) * 0.5f;
	Out.Curves[0] = Line(A, B);
	Out.Curves[1] = Line(A + Side, Middle + Side);
	Out.Curves[2] = Line(A - Side, Middle - Side);
	Out.Curves[3] = Line(Middle + Side, B + Side);
	Out.Curves[4] = Line(Middle - Side, B - Side);
	return Out;
}

std::uint32_t Word(float Value)
{
	std::uint32_t Out = 0;
	FMemory::Memcpy(&Out, &Value, sizeof(Out));
	return Out;
}

float FloatOf(std::uint32_t Word)
{
	float Out = 0.0f;
	FMemory::Memcpy(&Out, &Word, sizeof(Out));
	return Out;
}

void Record(const FSynthetic& Item, const FTransform& NetworkToWorld, const FVector2D& Origin, FVector4f* Out)
{
	const FVector T = NetworkToWorld.TransformPosition(FVector::ZeroVector) - FVector(Origin, 0.0);
	const FVector X = NetworkToWorld.TransformVector(FVector(100.0, 0.0, 0.0));
	const FVector Y = NetworkToWorld.TransformVector(FVector(0.0, 0.0, 100.0));
	const FVector Z = NetworkToWorld.TransformVector(FVector(0.0, -100.0, 0.0));
	const FVector4f Rows[3] = {FVector4f(float(X.X), float(Y.X), float(Z.X), float(T.X)), FVector4f(float(X.Y), float(Y.Y), float(Z.Y), float(T.Y)), FVector4f(float(X.Z), float(Y.Z), float(Z.Z), float(T.Z))};
	auto Place = [&Rows](const CSRoad::float3& P)
	{
		return FVector3f(Rows[0].X * P.x + Rows[0].Y * P.y + Rows[0].Z * P.z + Rows[0].W, Rows[1].X * P.x + Rows[1].Y * P.y + Rows[1].Z * P.z + Rows[1].W,
			Rows[2].X * P.x + Rows[2].Y * P.y + Rows[2].Z * P.z + Rows[2].W);
	};
	for (int32 Row = 0; Row < int32(CSRoad::RoadMapRoadStride); ++Row) Out[Row] = FVector4f::Zero();
	FVector3f Lo(1.0e30f), Hi(-1.0e30f);
	for (int32 K = 0; K < 5; ++K)
	{
		const CSRoad::Bezier4x3& Curve = Item.Curves[K];
		const FVector3f A = Place(Curve.a), B = Place(Curve.b), C = Place(Curve.c), D = Place(Curve.d);
		Out[3 + K * 3] = FVector4f(A.X, A.Y, A.Z, B.X);
		Out[4 + K * 3] = FVector4f(B.Y, B.Z, C.X, C.Y);
		Out[5 + K * 3] = FVector4f(C.Z, D.X, D.Y, D.Z);
		for (const FVector3f& P : {A, B, C, D})
		{
			Lo = FVector3f(FMath::Min(Lo.X, P.X), FMath::Min(Lo.Y, P.Y), FMath::Min(Lo.Z, P.Z));
			Hi = FVector3f(FMath::Max(Hi.X, P.X), FMath::Max(Hi.Y, P.Y), FMath::Max(Hi.Z, P.Z));
		}
	}
	const std::uint32_t Flags = CSRoad::RoadMapFlag::Valid | (Item.bElevated ? CSRoad::RoadMapFlag::Elevated : 0u) | (3u << 8) | (15u << 20);
	Out[0] = FVector4f(FloatOf(Flags), FloatOf(0xFFFFFFFFu), FloatOf(0xFFFFFFFFu), FloatOf(Item.Prefab));
	Out[1] = FVector4f(Lo.X, Lo.Y, Hi.X, Hi.Y);
	Out[2] = FVector4f(Lo.Z, Hi.Z, Item.Width * 0.5f * float(X.Size()), 1.0f);
	Out[CSRoad::RoadMapDeckRow] = FVector4f(Item.Bottom, 0.0f, 0.0f, 0.0f);
}

// A road map's mirror as FPiers reads it, slots given out as the map gives them (a free one first).
struct FMirror
{
	TArray<FVector4f> Roads;
	TArray<uint64> Keys;
	TMap<uint64, int32> SlotOf;
	TArray<int32> Free;
	uint64 Serial = 1;
	FVector2D Origin = FVector2D::ZeroVector;

	FVector4f* Slot(int32 Index) { return &Roads[Index * int32(CSRoad::RoadMapRoadStride)]; }

	void Put(const FSynthetic& Item, const FTransform& NetworkToWorld)
	{
		int32 Index = INDEX_NONE;
		if (const int32* Held = SlotOf.Find(Item.Key)) Index = *Held;
		else if (Free.Num() > 0) Index = Free.Pop();
		else
		{
			Index = Keys.Num();
			Keys.Add(0);
			Roads.AddZeroed(int32(CSRoad::RoadMapRoadStride));
		}
		SlotOf.Add(Item.Key, Index);
		Keys[Index] = Item.Key;
		Record(Item, NetworkToWorld, Origin, Slot(Index));
	}

	void Remove(uint64 Key)
	{
		int32 Index = INDEX_NONE;
		if (!SlotOf.RemoveAndCopyValue(Key, Index)) return;
		for (int32 Row = 0; Row < int32(CSRoad::RoadMapRoadStride); ++Row) Slot(Index)[Row] = FVector4f::Zero();
		Keys[Index] = 0;
		Free.Add(Index);
	}

	CSRoadBridgePiers::FMirrorView View() const
	{
		CSRoadBridgePiers::FMirrorView Out;
		Out.Serial = Serial;
		Out.Origin = Origin;
		Out.Roads = Roads;
		Out.Keys = Keys;
		return Out;
	}
};

// --- Instances. ---

// A component's instances as it holds them, and as a layout's piers make them; each sorted by its bytes.
TArray<FMatrix> Matrices(const UInstancedStaticMeshComponent& Component)
{
	TArray<FMatrix> Out;
	for (const FInstancedStaticMeshInstanceData& Instance : Component.PerInstanceSMData) Out.Add(Instance.Transform);
	Out.Sort([](const FMatrix& A, const FMatrix& B) { return FMemory::Memcmp(&A, &B, sizeof(FMatrix)) < 0; });
	return Out;
}

TArray<FMatrix> Expected(const FLayout& Layout, float ColumnWidth, float Footprint)
{
	TArray<FMatrix> Out;
	Layout.ForEachPier([&](std::uint64_t, int, const FPier& Pier)
	{
		FTransform Parts[3];
		CSRoadBridgePiers::Instances(Pier, ColumnWidth, Footprint, Parts);
		for (const FTransform& Part : Parts) Out.Add(Part.ToMatrixWithScale());
	});
	Out.Sort([](const FMatrix& A, const FMatrix& B) { return FMemory::Memcmp(&A, &B, sizeof(FMatrix)) < 0; });
	return Out;
}

bool SameMatrices(const TArray<FMatrix>& A, const TArray<FMatrix>& B)
{
	return A.Num() == B.Num() && (A.Num() == 0 || FMemory::Memcmp(A.GetData(), B.GetData(), sizeof(FMatrix) * A.Num()) == 0);
}

// A road network's content as the network spawns it (transient, out of undo), in a new editor world: its BridgePiers draw the piers.
ACSRoadNetworkContent* SpawnContent(UWorld& World)
{
	FActorSpawnParameters Parameters;
	Parameters.ObjectFlags = RF_Transient | RF_DuplicateTransient;
	return World.SpawnActor<ACSRoadNetworkContent>(ACSRoadNetworkContent::StaticClass(), FTransform::Identity, Parameters);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsLegacyTest, "PCGPlugins.CSRoadNet.Bridge.IslandsLegacy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsLegacyTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	// Build against the frozen Build: Bridge.Placement's networks and 200 random ones, with settings in and past their bounds.
	int32 Networks = 0;
	int32 Differ = 0;
	auto Compare = [&](const std::vector<FDeck>& Decks, const FSettings& Settings)
	{
		int SkippedLegacy = 0, Skipped = 0;
		const std::vector<FPier> Legacy = CSRoadBridgeIslandTests_Legacy::Build(Decks, Settings, &Ground, SkippedLegacy);
		const std::vector<FPier> Now = Build(Decks, Settings, &Ground, Skipped);
		++Networks;
		if (Differences(Legacy, Now) > 0 || SkippedLegacy != Skipped) ++Differ;
	};
	FDeck Bridge;
	Bridge.bElevated = true;
	Bridge.Points = {{-60, 12, 0}, {60, 12, 0}};
	FDeck Underpass;
	Underpass.Width = 12;
	Underpass.Points = {{0, 0, -30}, {0, 0, 30}};
	FDeck Viaduct = Bridge;
	Viaduct.Points = {{-60, 12, 0}, {0, 18, 20}, {60, 25, 0}};
	Compare({Bridge}, FSettings{});
	Compare({Bridge, Underpass}, FSettings{});
	Compare({Viaduct, Viaduct}, FSettings{});
	for (int32 Seed = 0; Seed < 200; ++Seed)
	{
		FRandomStream Random(Seed);
		std::vector<FDeck> Decks;
		const int32 Count = Random.RandRange(1, 80);
		for (int32 I = 0; I < Count; ++I) Decks.push_back(RandomRoad(Random, std::uint64_t(I + 1), 250.0f).Deck);
		FSettings Settings = RandomSettings(Random);
		if (Seed % 10 == 3) Settings = {4.0f, 0.5f, 0.2f};
		if (Seed % 10 == 7) Settings = {140.0f, 9.0f, 14.0f};
		Compare(Decks, Settings);
	}
	TestEqual(TEXT("Build against the frozen Build: networks that differ"), Differ, 0);
	AddInfo(FString::Printf(TEXT("%d networks laid out both ways"), Networks));

	// BuildPreview's deck: random edge geometry and compositions.
	FRandomStream Random(11);
	auto RandomCurve = [&Random]()
	{
		auto P = [&Random]() { return CSRoad::float3(Rand(Random, -400.0f, 400.0f), Rand(Random, -20.0f, 40.0f), Rand(Random, -400.0f, 400.0f)); };
		return CSRoad::Bezier4x3(P(), P(), P(), P());
	};
	int32 DecksDiffer = 0;
	for (int32 Case = 0; Case < 200; ++Case)
	{
		CSRoad::FComposition Composition;
		Composition.Data.m_Width = Rand(Random, 4.0f, 40.0f);
		Composition.Data.m_HeightRange = CSRoad::Bounds1(-Rand(Random, 0.0f, 3.0f), Rand(Random, 0.0f, 2.0f));
		const uint32 Kinds[4] = {0u, CSRoad::CompositionFlags_General_Elevated, CSRoad::CompositionFlags_General_Tunnel, CSRoad::CompositionFlags_General_Elevated | CSRoad::CompositionFlags_General_Tunnel};
		Composition.Data.m_Flags.m_General = Kinds[Case % 4] | CSRoad::CompositionFlags_General_Edge;
		CSRoad::FRoadInstance Instance;
		Instance.EdgeComposition = &Composition;
		CSRoad::EdgeGeometry Edge{};
		Edge.m_Start.m_Left = RandomCurve();
		Edge.m_Start.m_Right = RandomCurve();
		Edge.m_End.m_Left = RandomCurve();
		Edge.m_End.m_Right = RandomCurve();
		const FDeck Legacy = CSRoadBridgeIslandTests_Legacy::Deck(Instance, Edge);
		const FDeck Now = CSRoadBridgePiers::Deck(Instance, Edge);
		bool bSame = Legacy.Points.size() == Now.Points.size() && SameBits(Legacy.Width, Now.Width) && SameBits(Legacy.Bottom, Now.Bottom) && Legacy.bElevated == Now.bElevated;
		for (std::size_t I = 0; bSame && I < Legacy.Points.size(); ++I) bSame = SamePoint(Legacy.Points[I], Now.Points[I]);
		DecksDiffer += bSame ? 0 : 1;
	}
	TestEqual(TEXT("BuildPreview's deck against the frozen one: decks that differ"), DecksDiffer, 0);

	// BuildPreview's instances: random piers and widths.
	int32 PiersDiffer = 0;
	for (int32 Case = 0; Case < 500; ++Case)
	{
		FPier Pier;
		Pier.Top = {Rand(Random, -3000.0f, 3000.0f), Rand(Random, 3.0f, 40.0f), Rand(Random, -3000.0f, 3000.0f)};
		const float Angle = Rand(Random, -3.2f, 3.2f);
		Pier.Direction = {std::cos(Angle), Rand(Random, -0.1f, 0.1f), std::sin(Angle)};
		Pier.Ground = Rand(Random, -5.0f, 2.0f);
		Pier.Width = Rand(Random, 4.0f, 40.0f);
		const float ColumnWidth = CSRoadBridgePiers::ColumnWidth(Rand(Random, 0.2f, 6.0f));
		const float Footprint = CSRoadBridgePiers::Settings(30.0f, 3.0f, ColumnWidth).Footprint;
		TArray<FTransform> Legacy;
		CSRoadBridgeIslandTests_Legacy::Instances(Pier, ColumnWidth, Footprint, Legacy);
		FTransform Now[3];
		CSRoadBridgePiers::Instances(Pier, ColumnWidth, Footprint, Now);
		bool bSame = Legacy.Num() == 3;
		for (int32 K = 0; bSame && K < 3; ++K) bSame = SameTransform(Legacy[K], Now[K]);
		PiersDiffer += bSame ? 0 : 1;
	}
	TestEqual(TEXT("BuildPreview's instances against the frozen ones: piers that differ"), PiersDiffer, 0);
	return true;
}

// Random networks edited at random, step after step: the layout against Build of every deck at once, pier for pier; the changes it reports,
// applied to a copy, against what it holds; its islands against the brute force's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsRandomEditsTest, "PCGPlugins.CSRoadNet.Bridge.IslandsRandomEdits",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsRandomEditsTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	const float Area = 220.0f;
	int32 Steps = 0;
	int32 Wrong = 0;
	int32 ChangesWrong = 0;
	int32 IslandsWrong = 0;
	int32 Laid = 0;
	int32 Held = 0;
	double Milliseconds = 0.0;
	for (int32 Seed = 0; Seed < 24; ++Seed)
	{
		FRandomStream Random(1000 + Seed);
		const FSettings Settings = RandomSettings(Random);
		FNet Net;
		const int32 Count = Random.RandRange(20, 60);
		for (int32 I = 0; I < Count; ++I)
		{
			const std::uint64_t Key = Net.NextKey++;
			Net.Roads[Key] = RandomRoad(Random, Key, Area);
		}
		FLayout Layout;
		Layout.SetSettings(Settings, GroundAt(), nullptr);
		std::vector<FPierChange> Changes;
		Layout.Replace(AllRoads(Net), GroundAt(), &Changes);
		FHeld Copy;
		ApplyChanges(Copy, Changes);
		for (int32 Step = 0; Step <= 50; ++Step)
		{
			if (Step > 0)
			{
				std::vector<FRoadIn> Changed;
				std::vector<std::uint64_t> Gone;
				RandomEdit(Random, Net, Area, Changed, Gone);
				Changes.clear();
				Layout.Update(std::move(Changed), Gone, GroundAt(), &Changes);
				ApplyChanges(Copy, Changes);
				Laid += Layout.GetStats().RoadsLaidOut;
				Held += Layout.GetStats().Roads;
				Milliseconds += Layout.GetStats().Milliseconds;
			}
			++Steps;
			const int32 Differ = Differences(Layout, Settings);
			if (Differ > 0 && Wrong == 0) AddError(FString::Printf(TEXT("seed %d, step %d: %d piers differ from the whole layout"), Seed, Step, Differ));
			Wrong += Differ > 0 ? 1 : 0;
			ChangesWrong += SameHeld(Copy, HeldBy(Layout)) ? 0 : 1;
			if (Step % 5 == 0) IslandsWrong += Layout.Islands() == Islands(Net, Settings) ? 0 : 1;
		}
	}
	TestEqual(TEXT("steps whose piers differ from Build of every deck"), Wrong, 0);
	TestEqual(TEXT("steps whose changes, applied, differ from what the layout holds"), ChangesWrong, 0);
	TestEqual(TEXT("steps whose islands differ from the brute force's"), IslandsWrong, 0);
	AddInfo(FString::Printf(TEXT("%d steps: on average %.1f of %.1f roads laid out again an edit, %.3f ms"), Steps, double(Laid) / FMath::Max(Steps - 24, 1), double(Held) / FMath::Max(Steps - 24, 1),
		Milliseconds / FMath::Max(Steps - 24, 1)));
	return true;
}

// Two viaducts side by side joined into one island when they come within two footprints, and split again; a chain of three split by taking
// its middle away.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsMergeSplitTest, "PCGPlugins.CSRoadNet.Bridge.IslandsMergeSplit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsMergeSplitTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	FSettings Settings;
	Settings.Spacing = 20.0f;
	FLayout Layout;
	Layout.SetSettings(Settings, GroundAt(), nullptr);
	auto Viaduct = [](float X, float Z, float Length) { return MakeDeck({X, 0.0f, Z}, 0.0f, Length, 0.0f, 12.0f, 0.0f, 2, 10.0f, -0.7f, true); };
	std::vector<FRoadIn> Roads = {Road(1, Viaduct(0.0f, 0.0f, 120.0f)), Road(2, Viaduct(0.0f, 10.0f, 120.0f))};
	Layout.Replace(std::move(Roads), GroundAt(), nullptr);
	TestEqual(TEXT("10 m apart: islands"), int32(Layout.Islands().size()), 2);
	TestEqual(TEXT("10 m apart: piers that differ from Build"), Differences(Layout, Settings), 0);
	const std::vector<FPier> Apart = Layout.PiersInOrder();

	Layout.Update({Road(2, Viaduct(0.0f, 4.0f, 120.0f), 1)}, {}, GroundAt(), nullptr);
	TestEqual(TEXT("4 m apart: islands"), int32(Layout.Islands().size()), 1);
	TestEqual(TEXT("4 m apart: piers that differ from Build"), Differences(Layout, Settings), 0);
	TestTrue(TEXT("4 m apart: the second viaduct's piers give way"), Layout.GetStats().PierChanges > 0);

	Layout.Update({Road(2, Viaduct(0.0f, 10.0f, 120.0f), 2)}, {}, GroundAt(), nullptr);
	TestEqual(TEXT("apart again: islands"), int32(Layout.Islands().size()), 2);
	TestEqual(TEXT("apart again: the piers as they were"), Differences(Apart, Layout.PiersInOrder()), 0);

	// A chain: the middle overlaps both ends' viaducts 4 m off to the side.
	FLayout Chain;
	Chain.SetSettings(Settings, GroundAt(), nullptr);
	Chain.Replace({Road(11, Viaduct(0.0f, 0.0f, 120.0f)), Road(12, Viaduct(100.0f, 4.0f, 120.0f)), Road(13, Viaduct(200.0f, 0.0f, 120.0f))}, GroundAt(), nullptr);
	TestEqual(TEXT("chain: islands"), int32(Chain.Islands().size()), 1);
	TestEqual(TEXT("chain: piers that differ from Build"), Differences(Chain, Settings), 0);
	Chain.Update({}, {12}, GroundAt(), nullptr);
	TestEqual(TEXT("chain without its middle: islands"), int32(Chain.Islands().size()), 2);
	TestEqual(TEXT("chain without its middle: piers that differ from Build"), Differences(Chain, Settings), 0);
	return true;
}

// A road on the ground, in no island, dragged under a viaduct's pier and away: the viaduct's island is laid out again and its pier gives way,
// then comes back as it was. A wide road reaches past two footprints; a viaduct over another crosses it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsObstructionTest, "PCGPlugins.CSRoadNet.Bridge.IslandsObstruction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsObstructionTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	const FSettings Settings;
	FLayout Layout;
	Layout.SetSettings(Settings, GroundAt(), nullptr);
	const FDeck Viaduct = MakeDeck({0.0f, 0.0f, 0.0f}, 0.0f, 150.0f, 0.0f, 12.0f, 0.0f, 2, 10.0f, -0.7f, true);
	// 0.8 m up: above the rolling ground less half a metre everywhere, so it stands in the way wherever it passes.
	auto Street = [](float X, float Width) { return MakeDeck({X, 0.0f, -60.0f}, 1.5707964f, 120.0f, 0.0f, 0.8f, 0.0f, 2, Width, -0.35f, false); };
	Layout.Replace({Road(1, Viaduct), Road(2, Street(500.0f, 12.0f))}, GroundAt(), nullptr);
	const std::vector<FPier> Free = Layout.PiersInOrder();
	TestEqual(TEXT("street far away: piers that differ from Build"), Differences(Layout, Settings), 0);
	if (!TestTrue(TEXT("the viaduct has piers"), Free.size() > 1)) return false;

	Layout.Update({Road(2, Street(Free[0].Top.X, 12.0f), 1)}, {}, GroundAt(), nullptr);
	TestEqual(TEXT("street under a pier: piers that differ from Build"), Differences(Layout, Settings), 0);
	TestTrue(TEXT("street under a pier: the viaduct laid out again"), Layout.GetStats().IslandsLaidOut >= 1);
	TestTrue(TEXT("street under a pier: the pier gave way"), Differences(Free, Layout.PiersInOrder()) > 0);

	Layout.Update({Road(2, Street(500.0f, 12.0f), 2)}, {}, GroundAt(), nullptr);
	TestEqual(TEXT("street away again: the piers as they were"), Differences(Free, Layout.PiersInOrder()), 0);

	Layout.Update({Road(2, Street(Free[0].Top.X + 15.0f, 40.0f), 3)}, {}, GroundAt(), nullptr);
	TestEqual(TEXT("wide street 15 m off: piers that differ from Build"), Differences(Layout, Settings), 0);
	TestTrue(TEXT("wide street 15 m off: the pier gave way"), Differences(Free, Layout.PiersInOrder()) > 0);

	const FDeck Over = MakeDeck({75.0f, 0.0f, -70.0f}, 1.5707964f, 140.0f, 0.0f, 24.0f, 0.0f, 2, 10.0f, -0.7f, true);
	Layout.Update({Road(3, Over)}, {}, GroundAt(), nullptr);
	TestEqual(TEXT("a viaduct over it: piers that differ from Build"), Differences(Layout, Settings), 0);
	Layout.Update({}, {3}, GroundAt(), nullptr);
	TestEqual(TEXT("the viaduct over it gone: piers that differ from Build"), Differences(Layout, Settings), 0);
	return true;
}

// Two viaducts 2 m apart compete for every place: the one first in the order takes them. Their orders swapped, the other one does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsOrderTest, "PCGPlugins.CSRoadNet.Bridge.IslandsOrder",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsOrderTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	const FSettings Settings;
	auto Ordered = [](std::uint64_t Key, float Z, std::uint32_t Rank)
	{
		FRoadIn In = Road(Key, MakeDeck({0.0f, 0.0f, Z}, 0.0f, 150.0f, 0.0f, 12.0f, 0.0f, 2, 10.0f, -0.7f, true), Rank);
		In.Order.fill(0);
		In.Order[0] = Rank;
		return In;
	};
	FLayout Layout;
	Layout.SetSettings(Settings, GroundAt(), nullptr);
	Layout.Replace({Ordered(1, 0.0f, 1), Ordered(2, 2.0f, 2)}, GroundAt(), nullptr);
	TestEqual(TEXT("first in order: piers that differ from Build"), Differences(Layout, Settings), 0);
	FHeld Earlier = HeldBy(Layout);
	const float Middle = Earlier.count({1, 0}) ? Earlier[{1, 0}].Top.X : 0.0f;
	TestTrue(TEXT("the first viaduct stands at its spans' middles"), Earlier.count({1, 0}) && !(Earlier.count({2, 0}) && SameBits(Earlier[{2, 0}].Top.X, Middle)));

	Layout.Update({Ordered(1, 0.0f, 3), Ordered(2, 2.0f, 2)}, {}, GroundAt(), nullptr);
	TestEqual(TEXT("orders swapped: piers that differ from Build"), Differences(Layout, Settings), 0);
	FHeld Later = HeldBy(Layout);
	TestTrue(TEXT("orders swapped: the other viaduct stands at its spans' middles"), Later.count({2, 0}) && SameBits(Later[{2, 0}].Top.X, Middle));
	TestTrue(TEXT("orders swapped: the first one gives way"), !(Later.count({1, 0}) && SameBits(Later[{1, 0}].Top.X, Middle)));
	return true;
}

// The ground asked for once a candidate: a whole layout asks as often as Build; the roads sent again as they are ask nothing and lay nothing
// out; a road moved asks only for what was never tried; a forgotten box asks again for its candidates alone; settings that do not move the
// candidates ask nothing twice.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsGroundCacheTest, "PCGPlugins.CSRoadNet.Bridge.IslandsGroundCache",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsGroundCacheTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	FSettings Settings;
	int32 Calls = 0;
	int32 Repeats = 0;
	std::set<std::array<std::uint32_t, 3>> Asked;
	const FLayout::FGroundAt Counting = [&](FPoint Point)
	{
		++Calls;
		if (!Asked.insert({Word(Point.X), Word(Point.Y), Word(Point.Z)}).second) ++Repeats;
		return Ground(Point);
	};
	// Three clusters 600 m apart, each of a few viaducts and streets.
	FNet Net;
	FRandomStream Random(77);
	for (int32 Cluster = 0; Cluster < 3; ++Cluster) for (int32 I = 0; I < 12; ++I)
	{
		const std::uint64_t Key = Net.NextKey++;
		FRoadIn In = RandomRoad(Random, Key, 90.0f);
		In = Road(Key, Moved(In.Deck, float(Cluster) * 600.0f, 0.0f, 0.0f));
		Net.Roads[Key] = In;
	}
	std::vector<FDeck> Decks;
	for (const auto& Pair : Net.Roads) Decks.push_back(Pair.second.Deck);
	int32 BuildCalls = 0;
	int Skipped = 0;
	FLayout Layout;
	Layout.SetSettings(Settings, Counting, nullptr);
	Layout.Replace(AllRoads(Net), Counting, nullptr);
	(void)Build(Layout.DecksInOrder(), Settings, [&BuildCalls](FPoint Point) { ++BuildCalls; return Ground(Point); }, Skipped);
	TestEqual(TEXT("whole: ground asked as often as Build asks"), Calls, BuildCalls);
	TestEqual(TEXT("whole: no candidate asked twice"), Repeats, 0);

	Calls = 0;
	std::vector<FPierChange> Changes;
	Layout.Update(AllRoads(Net), {}, Counting, &Changes);
	TestEqual(TEXT("sent again as they are: ground asked"), Calls, 0);
	TestEqual(TEXT("sent again as they are: roads laid out"), Layout.GetStats().RoadsLaidOut, 0);
	TestEqual(TEXT("sent again as they are: changes"), int32(Changes.size()), 0);

	// A viaduct of the first cluster moved: only its candidates and those never tried before.
	std::uint64_t Moving = 0;
	for (const auto& Pair : Net.Roads)
	{
		FSpans Spans;
		if (Pair.second.Deck.Points.front().X < 300.0f && MakeSpans(Pair.second.Deck, Clamped(Settings), Spans)) Moving = Pair.first;
	}
	TestTrue(TEXT("a viaduct to move"), Moving != 0);
	if (Moving != 0)
	{
		Calls = 0;
		const FRoadIn Next = Road(Moving, Moved(Net.Roads[Moving].Deck, 3.0f, 0.0f, 2.0f), 9);
		Net.Roads[Moving] = Next;
		Layout.Update({Next}, {}, Counting, nullptr);
		TestEqual(TEXT("one moved: no candidate asked twice"), Repeats, 0);
		TestTrue(TEXT("one moved: the ground asked for its new candidates"), Calls > 0);
		TestEqual(TEXT("one moved: piers that differ from Build"), Differences(Layout, Settings), 0);
	}

	// The middle cluster's ground forgotten: asked again for its candidates alone; nothing changes on a ground that did not.
	Calls = 0;
	Asked.clear();
	Changes.clear();
	Layout.ForgetGround(300.0f, -1000.0f, 900.0f, 1000.0f);
	TestTrue(TEXT("forgotten: work to do"), Layout.HasForgotten());
	Layout.Update({}, {}, Counting, &Changes);
	TestTrue(TEXT("forgotten: the ground asked again"), Calls > 0);
	bool bInside = true;
	for (const auto& Point : Asked) bInside &= FloatOf(Point[0]) >= 300.0f && FloatOf(Point[0]) <= 900.0f;
	TestTrue(TEXT("forgotten: only the box's candidates asked"), bInside);
	TestEqual(TEXT("forgotten: changes on the same ground"), int32(Changes.size()), 0);

	// Settings that keep the candidates where they are ask nothing twice.
	Repeats = 0;
	Asked.clear();
	for (const float MinHeight : {5.0f, 2.0f})
	{
		Settings.MinHeight = MinHeight;
		Layout.SetSettings(Settings, Counting, nullptr);
		TestEqual(FString::Printf(TEXT("min height %.0f: piers that differ from Build"), MinHeight), Differences(Layout, Settings), 0);
	}
	Settings.Footprint = 4.5f;
	Layout.SetSettings(Settings, Counting, nullptr);
	TestEqual(TEXT("another footprint: piers that differ from Build"), Differences(Layout, Settings), 0);
	TestEqual(TEXT("min height and footprint: the ground asked twice"), Repeats, 0);
	Settings.Spacing = 22.0f;
	Layout.SetSettings(Settings, Counting, nullptr);
	TestEqual(TEXT("another spacing: piers that differ from Build"), Differences(Layout, Settings), 0);
	return true;
}

// Settings changed again and again on random networks: each time as Build lays them out.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsSettingsTest, "PCGPlugins.CSRoadNet.Bridge.IslandsSettings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsSettingsTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	int32 Wrong = 0;
	int32 Changed = 0;
	for (int32 Seed = 0; Seed < 12; ++Seed)
	{
		FRandomStream Random(5000 + Seed);
		FNet Net;
		for (int32 I = 0; I < 40; ++I)
		{
			const std::uint64_t Key = Net.NextKey++;
			Net.Roads[Key] = RandomRoad(Random, Key, 200.0f);
		}
		FLayout Layout;
		FSettings Settings = RandomSettings(Random);
		Layout.SetSettings(Settings, GroundAt(), nullptr);
		Layout.Replace(AllRoads(Net), GroundAt(), nullptr);
		FHeld Copy = HeldBy(Layout);
		for (int32 Step = 0; Step < 10; ++Step)
		{
			Settings = RandomSettings(Random);
			if (Step % 3 == 0) Settings.Spacing = Layout.GetSettings().Spacing;
			std::vector<FPierChange> Changes;
			Layout.SetSettings(Settings, GroundAt(), &Changes);
			ApplyChanges(Copy, Changes);
			Changed += int32(Changes.size());
			Wrong += Differences(Layout, Settings) > 0 || !SameHeld(Copy, HeldBy(Layout)) ? 1 : 0;
		}
	}
	TestEqual(TEXT("settings changed: layouts that differ from Build or from their changes"), Wrong, 0);
	AddInfo(FString::Printf(TEXT("%d piers changed over 120 changes of settings"), Changed));
	return true;
}

// Decks that are not sound (points not finite or far out, widths not finite or huge, too many cells) are left out at once, by Build and the
// layout alike; the others come out as without them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsDegenerateTest, "PCGPlugins.CSRoadNet.Bridge.IslandsDegenerate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsDegenerateTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	const FSettings Settings;
	FNet Net;
	FRandomStream Random(3);
	for (int32 I = 0; I < 30; ++I)
	{
		const std::uint64_t Key = Net.NextKey++;
		Net.Roads[Key] = RandomRoad(Random, Key, 150.0f);
	}
	const FNet SoundNet = Net;
	const float NaN = std::numeric_limits<float>::quiet_NaN();
	const float Inf = std::numeric_limits<float>::infinity();
	auto Bad = [&Net](FDeck Deck) { const std::uint64_t Key = Net.NextKey++; Net.Roads[Key] = Road(Key, std::move(Deck)); return Key; };
	const FDeck Viaduct = MakeDeck({0.0f, 0.0f, 0.0f}, 0.4f, 120.0f, 0.0f, 12.0f, 0.0f, 3, 10.0f, -0.7f, true);
	std::vector<std::uint64_t> BadKeys;
	FDeck Deck = Viaduct;
	Deck.Points[1].X = NaN;
	BadKeys.push_back(Bad(Deck));
	Deck = Viaduct;
	Deck.Points[0].X = -Inf;
	BadKeys.push_back(Bad(Deck));
	Deck = Viaduct;
	Deck.Points[2].Z = Inf;
	BadKeys.push_back(Bad(Deck));
	Deck = Viaduct;
	Deck.Points[1].Y = 1e8f;
	BadKeys.push_back(Bad(Deck));
	Deck = Viaduct;
	Deck.Width = NaN;
	BadKeys.push_back(Bad(Deck));
	Deck = Viaduct;
	Deck.Width = 1e6f;
	BadKeys.push_back(Bad(Deck));
	BadKeys.push_back(Bad(MakeDeck({-3.0e5f, 0.0f, 0.0f}, 0.0f, 7.0e5f, 0.0f, 12.0f, 0.0f, 2, 10.0f, -0.7f, true)));
	Deck = Viaduct;
	Deck.Points.clear();
	BadKeys.push_back(Bad(Deck));
	// Sound but of no use (one point; two in the same place), far from the rest: they may stand in the way of nothing.
	Deck = Moved(Viaduct, 5000.0f, 0.0f, 0.0f);
	Deck.Points.resize(1);
	BadKeys.push_back(Bad(Deck));
	Deck = Moved(Viaduct, 5000.0f, 0.0f, 0.0f);
	Deck.Points = {Deck.Points[0], Deck.Points[0]};
	BadKeys.push_back(Bad(Deck));

	const double Start = FPlatformTime::Seconds();
	FLayout Layout;
	Layout.SetSettings(Settings, GroundAt(), nullptr);
	Layout.Replace(AllRoads(Net), GroundAt(), nullptr);
	TestEqual(TEXT("with bad decks: piers that differ from Build"), Differences(Layout, Settings), 0);
	FLayout Clean;
	Clean.SetSettings(Settings, GroundAt(), nullptr);
	Clean.Replace(AllRoads(SoundNet), GroundAt(), nullptr);
	TestTrue(TEXT("with bad decks: the others' piers as without them"), SameHeld(HeldBy(Layout), HeldBy(Clean)));
	Layout.Update({}, BadKeys, GroundAt(), nullptr);
	TestEqual(TEXT("bad decks gone: piers that differ from Build"), Differences(Layout, Settings), 0);
	TestTrue(TEXT("bad decks laid out in well under a second"), FPlatformTime::Seconds() - Start < 2.0);
	return true;
}

// The piers that follow a road map: records made as the map writes them, in the network's own frame and in a turned, moved one; a whole
// build against Build of their decks and against the decks the records were made from; rounds of edits noted and then applied at once,
// against a fresh rebuild of the same map on another component; words of a record the decks do not read; a key the map no longer holds;
// another frame refused. The content's component stays out of undo.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsMirrorTest, "PCGPlugins.CSRoadNet.Bridge.IslandsMirror",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsMirrorTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkContent* Content = SpawnContent(*World);
	ACSRoadNetworkContent* Fresh = SpawnContent(*World);
	if (!TestNotNull(TEXT("content"), Content) || !TestNotNull(TEXT("another content"), Fresh) || !TestNotNull(TEXT("its bridge piers"), Content->BridgePiers.Get())) return false;
	TestFalse(TEXT("the content's bridge piers are out of undo"), Content->BridgePiers->HasAnyFlags(RF_Transactional));
	UInstancedStaticMeshComponent& Component = *Content->BridgePiers;
	UInstancedStaticMeshComponent& FreshComponent = *Fresh->BridgePiers;

	const FTransform Frames[2] = {FTransform::Identity, FTransform(FRotator(0.0, 15.0, 0.0), FVector(40000.0, -20000.0, 500.0))};
	const FVector2D Origins[2] = {FVector2D::ZeroVector, FVector2D(64000.0, -12800.0)};
	for (int32 Case = 0; Case < 2; ++Case)
	{
		const FString Name = Case == 0 ? TEXT("the network's frame") : TEXT("turned and moved");
		const FTransform& Frame = Frames[Case];
		FMirror Map;
		Map.Origin = Origins[Case];
		FRandomStream Random(21 + Case);
		std::map<std::uint64_t, FSynthetic> Roads;
		std::uint64_t NextKey = 1;
		auto RandomSynthetic = [&](std::uint64_t Key)
		{
			const bool bElevated = Random.FRand() < 0.6f;
			const CSRoad::float3 A(Rand(Random, -300.0f, 300.0f), bElevated ? Rand(Random, 6.0f, 20.0f) : 0.2f, Rand(Random, -300.0f, 300.0f));
			const float Angle = Rand(Random, 0.0f, 6.2831853f);
			const float Length = Rand(Random, 40.0f, 160.0f);
			const CSRoad::float3 B(A.x + std::cos(Angle) * Length, A.y + Rand(Random, -2.0f, 2.0f), A.z + std::sin(Angle) * Length);
			FSynthetic Made = Synthetic(Key, A, B, Rand(Random, 6.0f, 24.0f), bElevated);
			// A viaduct's deck as deep as its composition makes it: its record's deck row, which the piers' tops come from.
			if (bElevated) Made.Bottom = -Rand(Random, 0.35f, 2.5f);
			return Made;
		};
		for (int32 I = 0; I < 40; ++I)
		{
			const FSynthetic Made = RandomSynthetic(NextKey++);
			Roads[Made.Key] = Made;
			Map.Put(Made, Frame);
		}
		// Two viaducts side by side, to share an island.
		for (const float Z : {0.0f, 4.0f})
		{
			const FSynthetic Made = Synthetic(NextKey++, CSRoad::float3(-50.0f, 14.0f, 400.0f + Z), CSRoad::float3(90.0f, 14.0f, 400.0f + Z), 10.0f, true);
			Roads[Made.Key] = Made;
			Map.Put(Made, Frame);
		}
		// No world to trace and no terrain: the ground is 0 everywhere.
		const FLayout::FGroundAt Flat = [](FPoint) { return 0.0f; };
		CSRoadBridgePiers::FPiers Piers;
		auto Inputs = [&](UInstancedStaticMeshComponent& Target, const FTransform& NetworkToWorld)
		{
			CSRoadBridgePiers::FPiers::FInputs In;
			In.Mirror = Map.View();
			In.NetworkToWorld = NetworkToWorld;
			In.Component = &Target;
			return In;
		};
		const float ColumnWidth = CSRoadBridgePiers::ColumnWidth(1.5f);
		const FSettings Settings = CSRoadBridgePiers::Settings(30.0f, 3.0f, 1.5f);
		TestTrue(Name + TEXT(": rebuilt"), Piers.Rebuild(Inputs(Component, Frame)));
		TestEqual(Name + TEXT(": rebuilt: piers that differ from Build"), Differences(Piers.GetLayout(), Settings, Flat), 0);
		TestTrue(Name + TEXT(": rebuilt: instances as the piers make them"), SameMatrices(Matrices(Component), Expected(Piers.GetLayout(), ColumnWidth, ColumnWidth * 2)));
		// The decks out of the records against those the records were made from.
		{
			const std::vector<std::uint64_t> Keys = Piers.GetLayout().RoadsInOrder();
			const std::vector<FDeck> Decks = Piers.GetLayout().DecksInOrder();
			double Worst = 0.0;
			int32 BottomsDiffer = 0;
			for (std::size_t I = 0; I < Keys.size(); ++I)
			{
				const FSynthetic& Item = Roads[Keys[I]];
				const CSRoad::Bezier4x3 Halves[4] = {Item.Curves[1], Item.Curves[2], Item.Curves[3], Item.Curves[4]};
				const FDeck Made = CSRoadBridgePiers::DeckOfHalves(Halves, Item.Width, Item.Bottom, Item.bElevated);
				for (std::size_t P = 0; P < std::min(Made.Points.size(), Decks[I].Points.size()); ++P) Worst = FMath::Max(Worst, double(Distance(Made.Points[P], Decks[I].Points[P])));
				BottomsDiffer += SameBits(Decks[I].Bottom, Item.Bottom) ? 0 : 1;
			}
			TestTrue(Name + TEXT(": decks out of the records within 5 mm of those they were made from"), Worst < 0.005);
			TestEqual(Name + TEXT(": decks whose bottom is not their record's deck row, bit for bit"), BottomsDiffer, 0);
			AddInfo(FString::Printf(TEXT("%s: decks out of the records within %.3f mm"), *Name, Worst * 1000.0));
		}

		// Three rounds of edits, noted; the piers do not move until Apply.
		const TArray<FMatrix> Untouched = Matrices(Component);
		for (int32 Round = 0; Round < 3; ++Round)
		{
			TArray<uint64> Affected;
			TArray<uint64> Gone;
			auto PickKey = [&]()
			{
				auto It = Roads.begin();
				std::advance(It, Random.RandRange(0, int32(Roads.size()) - 1));
				return It->first;
			};
			for (int32 I = 0; I < 4; ++I)
			{
				// Moved, its key kept.
				const std::uint64_t Key = PickKey();
				FSynthetic Item = Roads[Key];
				const CSRoad::float3 Shift(Rand(Random, -6.0f, 6.0f), 0.0f, Rand(Random, -6.0f, 6.0f));
				for (CSRoad::Bezier4x3& Curve : Item.Curves) Curve = CSRoad::Bezier4x3(Curve.a + Shift, Curve.b + Shift, Curve.c + Shift, Curve.d + Shift);
				Roads[Key] = Item;
				Map.Put(Item, Frame);
				Affected.Add(Key);
			}
			for (int32 I = 0; I < 2; ++I)
			{
				// Moved under another key, and a new one.
				const std::uint64_t Key = PickKey();
				FSynthetic Item = Roads[Key];
				Roads.erase(Key);
				Map.Remove(Key);
				Gone.Add(Key);
				Item.Key = NextKey++;
				const CSRoad::float3 Shift(2.0f, 0.0f, 0.0f);
				for (CSRoad::Bezier4x3& Curve : Item.Curves) Curve = CSRoad::Bezier4x3(Curve.a + Shift, Curve.b + Shift, Curve.c + Shift, Curve.d + Shift);
				Roads[Item.Key] = Item;
				Map.Put(Item, Frame);
				Affected.Add(Item.Key);
				const FSynthetic Added = RandomSynthetic(NextKey++);
				Roads[Added.Key] = Added;
				Map.Put(Added, Frame);
				Affected.Add(Added.Key);
			}
			for (int32 I = 0; I < 2; ++I)
			{
				const std::uint64_t Key = PickKey();
				Roads.erase(Key);
				Map.Remove(Key);
				Gone.Add(Key);
			}
			Map.Serial++;
			Piers.Note(Affected, Gone);
		}
		TestTrue(Name + TEXT(": noted: work to do"), Piers.HasWork());
		TestTrue(Name + TEXT(": noted: the piers stay as they were"), SameMatrices(Untouched, Matrices(Component)));
		TestTrue(Name + TEXT(": applied"), Piers.Apply(Inputs(Component, Frame)));
		TestFalse(Name + TEXT(": applied: nothing left to do"), Piers.HasWork());
		TestEqual(Name + TEXT(": applied: piers that differ from Build"), Differences(Piers.GetLayout(), Settings, Flat), 0);
		CSRoadBridgePiers::FPiers Rebuilt;
		TestTrue(Name + TEXT(": the same map rebuilt elsewhere"), Rebuilt.Rebuild(Inputs(FreshComponent, Frame)));
		TestEqual(Name + TEXT(": applied against rebuilt: piers that differ"), Differences(Piers.GetLayout().PiersInOrder(), Rebuilt.GetLayout().PiersInOrder()), 0);
		TestTrue(Name + TEXT(": applied against rebuilt: instances"), SameMatrices(Matrices(Component), Matrices(FreshComponent)));
		AddInfo(FString::Printf(TEXT("%s: %d roads, %d piers in %d islands; the edits laid out %d islands again (%d roads)"), *Name, Piers.GetLayout().NumRoads(), Piers.NumPiers(),
			Piers.GetLayout().GetStats().Islands, Piers.GetLayout().GetStats().IslandsLaidOut, Piers.GetLayout().GetStats().RoadsLaidOut));

		// Words of a record no deck reads (its nodes, its strips, its z range and length, a junction's curve): nothing laid out again.
		{
			std::uint64_t Key = 0;
			for (const auto& Pair : Roads) if (Pair.second.bElevated) Key = Pair.first;
			const int32* Slot = Map.SlotOf.Find(Key);
			if (TestTrue(Name + TEXT(": an elevated road"), Slot != nullptr))
			{
				FVector4f* Words = Map.Slot(*Slot);
				Words[0].Y = FloatOf(7u);
				Words[0].Z = FloatOf(9u);
				Words[0].X = FloatOf(Word(Words[0].X) ^ (1u << 9));
				Words[2].X -= 1.0f;
				Words[2].W += 5.0f;
				Words[3 + 7 * 3] = FVector4f(1.0f, 2.0f, 3.0f, 4.0f);
				Map.Serial++;
				Piers.Note({Key}, {});
				TestTrue(Name + TEXT(": other words: applied"), Piers.Apply(Inputs(Component, Frame)));
				TestEqual(Name + TEXT(": other words: roads changed"), Piers.GetLayout().GetStats().Changed, 0);
				TestEqual(Name + TEXT(": other words: piers changed"), Piers.GetLayout().GetStats().PierChanges, 0);

				// Its deck row alone (a deeper deck): the road laid out again, its deck's bottom the row's.
				Words[CSRoad::RoadMapDeckRow].X -= 1.5f;
				const float Deeper = Words[CSRoad::RoadMapDeckRow].X;
				Map.Serial++;
				Piers.Note({Key}, {});
				TestTrue(Name + TEXT(": deck row: applied"), Piers.Apply(Inputs(Component, Frame)));
				TestEqual(Name + TEXT(": deck row: roads changed"), Piers.GetLayout().GetStats().Changed, 1);
				TestEqual(Name + TEXT(": deck row: piers that differ from Build"), Differences(Piers.GetLayout(), Settings, Flat), 0);
				bool bDeeper = false;
				const std::vector<std::uint64_t> Keys = Piers.GetLayout().RoadsInOrder();
				const std::vector<FDeck> Decks = Piers.GetLayout().DecksInOrder();
				for (std::size_t I = 0; I < Keys.size(); ++I) if (Keys[I] == Key) bDeeper = SameBits(Decks[I].Bottom, Deeper);
				TestTrue(Name + TEXT(": deck row: the deck's bottom is the row's"), bDeeper);
			}
		}
		// A key the map does not hold, noted: nothing held for it, nothing done.
		Piers.Note({NextKey + 1000}, {});
		TestTrue(Name + TEXT(": a key not held: applied"), Piers.Apply(Inputs(Component, Frame)));
		TestEqual(Name + TEXT(": a key not held: piers that differ from Build"), Differences(Piers.GetLayout(), Settings, Flat), 0);
		// The network moved without a whole build: Apply refuses.
		TestFalse(Name + TEXT(": another frame: refused"), Piers.Apply(Inputs(Component, FTransform(FVector(100.0, 0.0, 0.0)) * Frame)));
		Piers.Reset(&Component);
		TestEqual(Name + TEXT(": reset: instances"), Component.GetInstanceCount(), 0);
		TestFalse(Name + TEXT(": reset: not valid"), Piers.IsValid());
	}
	return true;
}

// The instances of a layout edited at random, kept on a real instanced component by their changes: after every step the component holds what
// the piers make, three a pier, nothing more. Other widths are refused (the caller writes everything).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsInstancesTest, "PCGPlugins.CSRoadNet.Bridge.IslandsInstances",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCSRoadBridgeIslandsInstancesTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkContent* Content = SpawnContent(*World);
	if (!TestNotNull(TEXT("content"), Content) || !TestNotNull(TEXT("its bridge piers"), Content->BridgePiers.Get())) return false;
	UInstancedStaticMeshComponent& Component = *Content->BridgePiers;
	const float ColumnWidth = 1.5f;
	const float Footprint = 3.0f;
	FRandomStream Random(404);
	FNet Net;
	for (int32 I = 0; I < 40; ++I)
	{
		const std::uint64_t Key = Net.NextKey++;
		Net.Roads[Key] = RandomRoad(Random, Key, 200.0f);
	}
	FLayout Layout;
	Layout.SetSettings(CSRoadBridgePiers::Settings(25.0f, 3.0f, ColumnWidth), GroundAt(), nullptr);
	Layout.Replace(AllRoads(Net), GroundAt(), nullptr);
	CSRoadBridgePiers::FInstances Instances;
	Instances.Rewrite(Component, Layout, ColumnWidth, Footprint);
	TestTrue(TEXT("written whole"), SameMatrices(Matrices(Component), Expected(Layout, ColumnWidth, Footprint)));
	int32 Wrong = 0;
	int32 Refused = 0;
	for (int32 Step = 0; Step < 80; ++Step)
	{
		std::vector<FRoadIn> Changed;
		std::vector<std::uint64_t> Gone;
		RandomEdit(Random, Net, 200.0f, Changed, Gone);
		std::vector<FPierChange> Changes;
		Layout.Update(std::move(Changed), Gone, GroundAt(), &Changes);
		Refused += Instances.Apply(Component, Changes, ColumnWidth, Footprint) ? 0 : 1;
		Wrong += SameMatrices(Matrices(Component), Expected(Layout, ColumnWidth, Footprint)) && Component.GetInstanceCount() == Layout.NumPiers() * 3 ? 0 : 1;
	}
	TestEqual(TEXT("steps refused"), Refused, 0);
	TestEqual(TEXT("steps whose instances differ from what the piers make"), Wrong, 0);
	TestFalse(TEXT("other widths refused"), Instances.Apply(Component, {}, ColumnWidth * 2.0f, Footprint));
	return true;
}

// The piers that follow a real road map (CSRoadMapGpu.h): straight roads written into it (WriteSyntheticForTest; the network here is the
// world), its mirror caught up, the piers rebuilt from it with their decks where the roads were written; one update moving, removing and
// adding roads, noted and applied, against the same map rebuilt on another component.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsRoadMapTest, "PCGPlugins.CSRoadNet.Bridge.IslandsRoadMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadBridgeIslandsRoadMapTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkContent* Content = SpawnContent(*World);
	ACSRoadNetworkContent* Fresh = SpawnContent(*World);
	if (!TestNotNull(TEXT("content"), Content) || !TestNotNull(TEXT("another content"), Fresh)) return false;
	CSRoad::FRoadMapGpu Map(FVector2D(12800.0, -6400.0));
	FRandomStream Random(31);
	TMap<uint64, CSRoad::FRoadMapSyntheticRoad> Roads;
	uint64 NextKey = 1;
	auto NewRoad = [&Random](uint64 Key)
	{
		CSRoad::FRoadMapSyntheticRoad Out;
		Out.Key = Key;
		Out.StartNode = Key * 2;
		Out.EndNode = Key * 2 + 1;
		const bool bElevated = Random.FRand() < 0.6f;
		Out.Start = FVector(Rand(Random, -30000.0f, 30000.0f), Rand(Random, -30000.0f, 30000.0f), bElevated ? Rand(Random, 600.0f, 2000.0f) : 20.0f);
		const double Angle = Rand(Random, 0.0f, 6.2831853f);
		const double Length = Rand(Random, 4000.0f, 16000.0f);
		Out.End = Out.Start + FVector(FMath::Cos(Angle) * Length, FMath::Sin(Angle) * Length, Rand(Random, -200.0f, 200.0f));
		Out.HalfWidth = Rand(Random, 300.0f, 1200.0f);
		Out.Flags = bElevated ? CSRoad::RoadMapFlag::Elevated : 0u;
		if (bElevated) Out.DeckBottom = -Rand(Random, 0.35f, 2.5f);
		return Out;
	};
	TArray<CSRoad::FRoadMapSyntheticRoad> Put;
	for (int32 I = 0; I < 40; ++I)
	{
		const CSRoad::FRoadMapSyntheticRoad Made = NewRoad(NextKey++);
		Roads.Add(Made.Key, Made);
		Put.Add(Made);
	}
	Map.WriteSyntheticForTest(Put);
	if (!TestTrue(TEXT("the mirror caught up"), Map.CatchUpMirror())) return false;
	// No world to trace and no terrain: the ground is 0 everywhere.
	const FLayout::FGroundAt Flat = [](FPoint) { return 0.0f; };
	const FSettings Settings = CSRoadBridgePiers::Settings(30.0f, 3.0f, 1.5f);
	auto Inputs = [&Map](UInstancedStaticMeshComponent& Target)
	{
		CSRoadBridgePiers::FPiers::FInputs In;
		In.Mirror = CSRoadBridgePiers::ViewOf(Map.GetMirror());
		In.Component = &Target;
		return In;
	};
	CSRoadBridgePiers::FPiers Piers;
	TestTrue(TEXT("rebuilt from the map"), Piers.Rebuild(Inputs(*Content->BridgePiers)));
	TestEqual(TEXT("rebuilt: roads"), Piers.GetLayout().NumRoads(), Roads.Num());
	TestTrue(TEXT("rebuilt: some piers"), Piers.NumPiers() > 0);
	TestEqual(TEXT("rebuilt: piers that differ from Build"), Differences(Piers.GetLayout(), Settings, Flat), 0);
	{
		// Each deck's ends where its road was written (world cm to the network's metres: x, z up, -y) and its width as written.
		const std::vector<std::uint64_t> Keys = Piers.GetLayout().RoadsInOrder();
		const std::vector<FDeck> Decks = Piers.GetLayout().DecksInOrder();
		double Worst = 0.0;
		double WorstWidth = 0.0;
		int32 BottomsDiffer = 0;
		for (std::size_t I = 0; I < Keys.size(); ++I)
		{
			const CSRoad::FRoadMapSyntheticRoad* Item = Roads.Find(Keys[I]);
			if (!Item || Decks[I].Points.size() != 130)
			{
				Worst = 1e9;
				continue;
			}
			const FPoint Start{float(Item->Start.X * 0.01), float(Item->Start.Z * 0.01), float(-Item->Start.Y * 0.01)};
			const FPoint End{float(Item->End.X * 0.01), float(Item->End.Z * 0.01), float(-Item->End.Y * 0.01)};
			Worst = FMath::Max(Worst, double(FMath::Max(Distance(Decks[I].Points.front(), Start), Distance(Decks[I].Points.back(), End))));
			WorstWidth = FMath::Max(WorstWidth, FMath::Abs(double(Decks[I].Width) - Item->HalfWidth * 0.02));
			BottomsDiffer += SameBits(Decks[I].Bottom, Item->DeckBottom) ? 0 : 1;
		}
		TestTrue(TEXT("rebuilt: the decks' ends where the roads were written, within 1 cm"), Worst < 0.01);
		TestTrue(TEXT("rebuilt: the decks' widths as written, within 1 mm"), WorstWidth < 0.001);
		TestEqual(TEXT("rebuilt: decks whose bottom is not the one written, bit for bit"), BottomsDiffer, 0);
	}

	// One update: five roads moved (their keys kept), three removed, three added; noted, and applied once the mirror has caught up.
	TArray<uint64> Keys;
	Roads.GetKeys(Keys);
	TArray<CSRoad::FRoadMapSyntheticRoad> Next;
	TArray<uint64> Removed;
	TArray<uint64> Affected;
	for (int32 I = 0; I < 5; ++I)
	{
		CSRoad::FRoadMapSyntheticRoad Item = Roads.FindChecked(Keys[I]);
		const FVector Shift(Rand(Random, -600.0f, 600.0f), Rand(Random, -600.0f, 600.0f), 0.0);
		Item.Start += Shift;
		Item.End += Shift;
		Roads.Add(Item.Key, Item);
		Next.Add(Item);
		Affected.Add(Item.Key);
	}
	for (int32 I = 5; I < 8; ++I)
	{
		Roads.Remove(Keys[I]);
		Removed.Add(Keys[I]);
	}
	for (int32 I = 0; I < 3; ++I)
	{
		const CSRoad::FRoadMapSyntheticRoad Made = NewRoad(NextKey++);
		Roads.Add(Made.Key, Made);
		Next.Add(Made);
		Affected.Add(Made.Key);
	}
	Map.WriteSyntheticForTest(Next, Removed);
	if (!TestTrue(TEXT("the mirror caught up again"), Map.CatchUpMirror())) return false;
	Piers.Note(Affected, Removed);
	TestTrue(TEXT("applied"), Piers.Apply(Inputs(*Content->BridgePiers)));
	TestEqual(TEXT("applied: roads"), Piers.GetLayout().NumRoads(), Roads.Num());
	TestEqual(TEXT("applied: piers that differ from Build"), Differences(Piers.GetLayout(), Settings, Flat), 0);
	CSRoadBridgePiers::FPiers Rebuilt;
	TestTrue(TEXT("the same map rebuilt elsewhere"), Rebuilt.Rebuild(Inputs(*Fresh->BridgePiers)));
	TestEqual(TEXT("applied against rebuilt: piers that differ"), Differences(Piers.GetLayout().PiersInOrder(), Rebuilt.GetLayout().PiersInOrder()), 0);
	TestTrue(TEXT("applied against rebuilt: instances"), SameMatrices(Matrices(*Content->BridgePiers), Matrices(*Fresh->BridgePiers)));
	return true;
}

// Palmsland: every road's deck from the whole network's GPU geometry (its terrain the ground). The layout against Build of its decks pier for
// pier, and against the build's own order as BuildPreview lays it out; 20 viaducts moved one at a time, each against Build; and what the road
// map's records change: decks out of them (their bottom the deck row's) against the build's, and the piers laid out from them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsPalmslandTest, "PCGPlugins.CSRoadNet.Bridge.IslandsPalmsland",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadBridgeIslandsPalmslandTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	const FString Path = CSRoadTest::PalmslandNetwork();
	if (!Lib.bLoaded || !FPaths::FileExists(Path))
	{
		AddWarning(TEXT("Palmsland network missing (skipped)"));
		return true;
	}
	CSRoad::FSavedNetwork Network;
	FString Error;
	if (!Network.Load(Path, &Lib.Assets, true, Error))
	{
		AddError(Error);
		return false;
	}
	const CSRoad::FSavedTerrain* Terrain = Network.Terrain.IsValid() ? &Network.Terrain : nullptr;
	CSRoad::FGraph Graph;
	Graph.bLeftHandTraffic = Network.bLeftHandTraffic;
	CSRoad::FGpuGeometryInput Input;
	CSRoad::FGpuGeometryResult Geometry;
	if (!TestTrue(TEXT("the whole network's geometry"), Graph.Build(Lib.Assets, Network.Roads, Network.Nodes, Error) && Input.Build(Graph, Lib.Assets, Terrain, Error) && CSRoad::RunGeometryBlocking(Input, Geometry, Error)))
	{
		AddError(Error);
		return false;
	}
	auto TerrainAt = [Terrain](FPoint Point) { return Terrain ? Terrain->Sample(CSRoad::float3(Point.X, Point.Y, Point.Z)) : 0.0f; };
	const FLayout::FGroundAt TerrainGround = TerrainAt;
	const FSettings Settings = CSRoadBridgePiers::Settings(30.0f, 3.0f, 1.5f);

	// As BuildPreview lays them out: the build's order.
	std::vector<FDeck> Decks;
	int32 DecksDiffer = 0;
	for (const CSRoad::FRoadInstance& Instance : Graph.Roads)
	{
		Decks.push_back(CSRoadBridgePiers::Deck(Instance, Geometry.Edges[Instance.Entity]));
		const FDeck Legacy = CSRoadBridgeIslandTests_Legacy::Deck(Instance, Geometry.Edges[Instance.Entity]);
		bool bSame = Legacy.Points.size() == Decks.back().Points.size();
		for (std::size_t I = 0; bSame && I < Legacy.Points.size(); ++I) bSame = SamePoint(Legacy.Points[I], Decks.back().Points[I]);
		DecksDiffer += bSame ? 0 : 1;
	}
	TestEqual(TEXT("decks against BuildPreview's frozen deck: decks that differ"), DecksDiffer, 0);
	double Start = FPlatformTime::Seconds();
	int SkippedNow = 0;
	const std::vector<FPier> Now = Build(Decks, Settings, TerrainAt, SkippedNow);
	const double BuildMs = (FPlatformTime::Seconds() - Start) * 1000.0;

	// The layout: its order the centre curve's control points, as the piers that follow the road map take it.
	std::vector<FRoadIn> Roads;
	for (int32 R = 0; R < Graph.Roads.Num(); ++R)
	{
		FRoadIn In = Road(std::uint64_t(R) + 1, Decks[R]);
		const CSRoad::Bezier4x3& Curve = Graph.CurveData[Graph.Roads[R].Entity].m_Bezier;
		int32 W = 0;
		for (const CSRoad::float3& Point : {Curve.a, Curve.d, Curve.b, Curve.c})
		{
			In.Order[W++] = OrderWord(Point.x);
			In.Order[W++] = OrderWord(Point.y);
			In.Order[W++] = OrderWord(Point.z);
		}
		Roads.push_back(std::move(In));
	}
	FLayout Layout;
	Layout.SetSettings(Settings, TerrainGround, nullptr);
	Start = FPlatformTime::Seconds();
	Layout.Replace(std::vector<FRoadIn>(Roads), TerrainGround, nullptr);
	const double LayoutMs = (FPlatformTime::Seconds() - Start) * 1000.0;
	int32 WholePiers = 0;
	TestEqual(TEXT("the layout against Build of its decks: what differs"), Differences(Layout, Settings, TerrainGround, &WholePiers), 0);
	// Against the build's order: the same places, but which of two roads close together stands on one may differ.
	std::set<std::array<std::uint32_t, 3>> NowTops;
	for (const FPier& Pier : Now) NowTops.insert({Word(Pier.Top.X), Word(Pier.Top.Y), Word(Pier.Top.Z)});
	int32 Elsewhere = 0;
	Layout.ForEachPier([&](std::uint64_t, int, const FPier& Pier) { Elsewhere += NowTops.count({Word(Pier.Top.X), Word(Pier.Top.Y), Word(Pier.Top.Z)}) ? 0 : 1; });
	const FLayoutStats& Stats = Layout.GetStats();
	AddInfo(FString::Printf(TEXT("%d roads, %d elevated: the build's order %d piers (%d places skipped) in %.1f ms; the layout %d piers in %d islands (the largest %d roads) in %.1f ms, %d of them where the build's order has none"),
		Graph.Roads.Num(), Stats.Elevated, int32(Now.size()), SkippedNow, BuildMs, Stats.Piers, Stats.Islands, Stats.LargestIsland, LayoutMs, Elsewhere));

	// 20 viaducts moved, one at a time.
	FRandomStream Random(9);
	std::vector<std::uint64_t> Viaducts;
	for (const FRoadIn& In : Roads)
	{
		FSpans Spans;
		if (In.Deck.bElevated && MakeSpans(In.Deck, Settings, Spans)) Viaducts.push_back(In.Key);
	}
	double WorstMs = 0.0;
	double TotalMs = 0.0;
	int32 Wrong = 0;
	int32 Moves = 0;
	std::map<std::uint64_t, FRoadIn> ByKey;
	for (FRoadIn& In : Roads) ByKey[In.Key] = In;
	std::uint64_t NextKey = std::uint64_t(Graph.Roads.Num()) + 1;
	for (int32 Move = 0; Move < 20 && !Viaducts.empty(); ++Move)
	{
		const int32 Index = Random.RandRange(0, int32(Viaducts.size()) - 1);
		const std::uint64_t Key = Viaducts[Index];
		FRoadIn Next = Road(NextKey++, Moved(ByKey[Key].Deck, Rand(Random, -3.0f, 3.0f), 0.0f, Rand(Random, -3.0f, 3.0f)));
		Next.Order = ByKey[Key].Order;
		ByKey.erase(Key);
		ByKey[Next.Key] = Next;
		Viaducts[Index] = Next.Key;
		Layout.Update({Next}, {Key}, TerrainGround, nullptr);
		TotalMs += Layout.GetStats().Milliseconds;
		WorstMs = FMath::Max(WorstMs, Layout.GetStats().Milliseconds);
		Wrong += Differences(Layout, Settings, TerrainGround) > 0 ? 1 : 0;
		++Moves;
	}
	TestEqual(TEXT("viaducts moved: layouts that differ from Build"), Wrong, 0);
	AddInfo(FString::Printf(TEXT("%d viaducts moved one at a time: %.2f ms on average, %.2f ms at most"), Moves, TotalMs / FMath::Max(Moves, 1), WorstMs));

	// The road map's records, made from the same geometry (the network at the origin) as the map's write pass makes them, its deck row the
	// road's own edge composition's bottom (CSRoadMapGpu.h, RoadMapDeckRow): decks out of them against the build's, and the piers laid out
	// from them against the build's own.
	TArray<FVector4f> Records;
	Records.AddZeroed(Graph.Roads.Num() * int32(CSRoad::RoadMapRoadStride));
	for (int32 R = 0; R < Graph.Roads.Num(); ++R)
	{
		const CSRoad::FRoadInstance& Instance = Graph.Roads[R];
		const CSRoad::EdgeGeometry& Edge = Geometry.Edges[Instance.Entity];
		FSynthetic Made;
		Made.Key = std::uint64_t(R) + 1;
		Made.Curves[0] = Graph.CurveData[Instance.Entity].m_Bezier;
		Made.Curves[1] = Edge.m_Start.m_Left;
		Made.Curves[2] = Edge.m_Start.m_Right;
		Made.Curves[3] = Edge.m_End.m_Left;
		Made.Curves[4] = Edge.m_End.m_Right;
		Made.Width = Instance.EdgeComposition->Data.m_Width;
		Made.bElevated = Decks[R].bElevated;
		Made.Bottom = FMath::Min(-0.35f, Instance.EdgeComposition->Data.m_HeightRange.min);
		Record(Made, FTransform::Identity, FVector2D::ZeroVector, &Records[R * int32(CSRoad::RoadMapRoadStride)]);
	}
	const float Scale = CSRoadBridgePiers::WidthScale(FTransform::Identity);
	std::vector<FDeck> MapDecks;
	double WorstPoint = 0.0;
	double WorstWidth = 0.0;
	int32 BottomsDiffer = 0;
	double WorstBottom = 0.0;
	for (int32 R = 0; R < Graph.Roads.Num(); ++R)
	{
		FRoadIn In;
		if (!CSRoadBridgePiers::DeckOfRecord(&Records[R * int32(CSRoad::RoadMapRoadStride)], std::uint64_t(R) + 1, FVector2D::ZeroVector, FTransform::Identity, Scale, In))
		{
			MapDecks.push_back(FDeck());
			continue;
		}
		for (std::size_t P = 0; P < std::min(In.Deck.Points.size(), Decks[R].Points.size()); ++P) WorstPoint = FMath::Max(WorstPoint, double(Distance(In.Deck.Points[P], Decks[R].Points[P])));
		WorstWidth = FMath::Max(WorstWidth, double(FMath::Abs(In.Deck.Width - Decks[R].Width)));
		if (Decks[R].bElevated && !SameBits(In.Deck.Bottom, Decks[R].Bottom))
		{
			++BottomsDiffer;
			WorstBottom = FMath::Max(WorstBottom, double(FMath::Abs(In.Deck.Bottom - Decks[R].Bottom)));
		}
		MapDecks.push_back(In.Deck);
	}
	int SkippedMap = 0;
	const std::vector<FPier> FromMap = Build(MapDecks, Settings, TerrainAt, SkippedMap);
	// A pier stands where the build's does when the build has one on the same road within 1 cm: counted both ways.
	std::map<int, std::vector<FPoint>> NowByRoad, MapByRoad;
	for (const FPier& Pier : Now) NowByRoad[Pier.Road].push_back(Pier.Top);
	for (const FPier& Pier : FromMap) MapByRoad[Pier.Road].push_back(Pier.Top);
	auto Unmatched = [](const std::vector<FPier>& Piers, const std::map<int, std::vector<FPoint>>& Others)
	{
		int32 Out = 0;
		for (const FPier& Pier : Piers)
		{
			const auto Found = Others.find(Pier.Road);
			bool bNear = false;
			if (Found != Others.end()) for (const FPoint& Top : Found->second) bNear |= Distance(Top, Pier.Top) < 0.01f;
			Out += bNear ? 0 : 1;
		}
		return Out;
	};
	const int32 MapElsewhere = Unmatched(FromMap, NowByRoad);
	const int32 MapMissing = Unmatched(Now, MapByRoad);
	TestTrue(TEXT("decks out of the road map's records within 5 mm of the build's"), WorstPoint < 0.005);
	TestEqual(TEXT("elevated decks out of the road map's records whose bottom is not the build's, bit for bit"), BottomsDiffer, 0);
	AddInfo(FString::Printf(TEXT("the road map's decks: points within %.3f mm, widths within %.4f m; %d elevated roads whose bottom the deck row gives otherwise (by up to %.2f m); laid out from them %d piers (%d skipped) against %d (%d skipped), %d of them elsewhere by 1 cm or more, %d of the build's with none within 1 cm"),
		WorstPoint * 1000.0, WorstWidth, BottomsDiffer, WorstBottom, int32(FromMap.size()), SkippedMap, int32(Now.size()), SkippedNow, MapElsewhere, MapMissing));
	return true;
}

namespace CSRoadBridgeIslandTests
{
// A console variable set for a test's time, then as it was.
struct FScopedCVar
{
	IConsoleVariable* Variable = nullptr;
	FString Was;

	FScopedCVar(const TCHAR* Name, const TCHAR* Value)
		: Variable(IConsoleManager::Get().FindConsoleVariable(Name))
	{
		if (!Variable) return;
		Was = Variable->GetString();
		Variable->Set(Value, ECVF_SetByConsole);
	}
	~FScopedCVar()
	{
		if (Variable) Variable->Set(*Was, ECVF_SetByConsole);
	}
};

// Frames as the editor runs them, at least one, until Busy says the network is done (3000 at most).
void Frames(ACSRoadNetworkActor& Network, TFunctionRef<bool()> Busy)
{
	for (int32 Frame = 0; Frame < 3000; ++Frame)
	{
		Network.Tick(0.0f);
		FTSTicker::GetCoreTicker().Tick(0.0f);
		FlushRenderingCommands();
		if (!Busy()) return;
		FPlatformProcess::Sleep(0.002f);
	}
}

// A spline road of a network through points of the network's space (cm), straight between them.
ACSRoadSplineActor* SplineRoad(UWorld& World, ACSRoadNetworkActor& Network, const TArray<FVector>& Local, const TCHAR* Prefab)
{
	ACSRoadSplineActor* Out = World.SpawnActor<ACSRoadSplineActor>();
	if (!Out) return nullptr;
	Out->AttachToActor(&Network, FAttachmentTransformRules::KeepWorldTransform);
	Out->Spline->Prefab = Prefab;
	TArray<FVector> Points;
	for (const FVector& Point : Local) Points.Add(Network.GetActorTransform().TransformPosition(Point));
	Out->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::World);
	for (int32 I = 0; I < Points.Num(); ++I) Out->Spline->SetSplinePointType(I, ESplinePointType::Linear, I + 1 == Points.Num());
	return Out;
}
}

// A road network building in tiles lays its piers out from its road map (CSRoad.BridgeIslands 1, CSRoadNetworkPreview.h; the network turned
// and moved): a ground road, two viaducts across it 10 and 12 m up and 120 m apart, a slab of ground 2 m high under one. The other viaduct
// dragged sideways over three edits without edits settling in between, to where its piers and the first's join and the first's deck stands
// in its way, then left to settle; then over two edits more, apart again, and left to settle. While dragged the piers stay as they were and
// each edit's roads are noted; settled, every note is taken, fewer places are traced than a whole Rebuild traces, and the piers are those a
// whole Rebuild from the map lays out (pier for pier, instance for instance) and those Build lays out from every deck at once on the same
// ground. Then the spacing changed, the material set (on the component at once), the piers turned off (none) and on again (all of them),
// and the Reground button (the same piers, every place traced again): each against a whole Rebuild.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadBridgeIslandsNetworkTest, "PCGPlugins.CSRoadNet.Bridge.IslandsNetwork",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadBridgeIslandsNetworkTest::RunTest(const FString& Parameters)
{
	using namespace CSRoadBridgeIslandTests;
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const FScopedCVar Switch(TEXT("CSRoad.BridgeIslands"), TEXT("1"));
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	const FTransform Placement(FRotator(0.0, 15.0, 0.0), FVector(40000.0, -20000.0, 0.0));
	ACSRoadNetworkActor* Network = World->SpawnActorDeferred<ACSRoadNetworkActor>(ACSRoadNetworkActor::StaticClass(), Placement);
	if (!TestNotNull(TEXT("network"), Network)) return false;
	Network->bBuildOnLoad = false;
	Network->bLocalUpdate = true;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bBakeNanite = false;
	Network->bBuildMarkings = false;
	Network->bShowTraffic = false;
	Network->MinFreeVideoMemory = 0;
	Network->FinishSpawning(Placement);
	ACSRoadSplineActor* Street = SplineRoad(*World, *Network, { FVector(-30000.0, 0.0, 0.0), FVector(30000.0, 0.0, 0.0) }, TEXT("Medium Road"));
	ACSRoadSplineActor* Fixed = SplineRoad(*World, *Network, { FVector(-6000.0, -20000.0, 1000.0), FVector(-6000.0, 20000.0, 1000.0) }, TEXT("Medium Road"));
	ACSRoadSplineActor* Dragged = SplineRoad(*World, *Network, { FVector(6000.0, -20000.0, 1200.0), FVector(6000.0, 20000.0, 1200.0) }, TEXT("Medium Road"));
	if (!TestTrue(TEXT("roads"), Street && Fixed && Dragged)) return false;
	// The slab: 40 x 40 m, its top 2 m up, under the fixed viaduct and where the dragged one goes.
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	const FTransform SlabAt(Placement.GetRotation(), Placement.TransformPosition(FVector(-6000.0, 12000.0, 100.0)), FVector(40.0, 40.0, 2.0));
	AStaticMeshActor* Slab = Cube ? World->SpawnActorDeferred<AStaticMeshActor>(AStaticMeshActor::StaticClass(), SlabAt) : nullptr;
	if (Slab)
	{
		Slab->GetStaticMeshComponent()->SetStaticMesh(Cube);
		Slab->FinishSpawning(SlabAt);
	}

	auto Settled = [Network]() { return !(Network->IsBuilding() || Network->IsUpdatePending() || Network->IsPreviewPending() || Network->IsBridgePiersPending()); };
	Network->Rebuild();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	Frames(*Network, [&Settled]() { return !Settled(); });
	if (!TestTrue(TEXT("built: settled"), Settled())) return false;
	const FCSRoadNetworkPreview* State = Network->PreviewForTest();
	UInstancedStaticMeshComponent* Component = Network->GetContent() ? Network->GetContent()->BridgePiers.Get() : nullptr;
	const CSRoad::FRoadMapGpu* Map = Network->GetRoadMap();
	if (!TestNotNull(TEXT("the piers' state"), State) || !TestNotNull(TEXT("the piers' component"), Component) || !TestNotNull(TEXT("road map"), Map)) return false;
	ACSRoadNetworkContent* WholeContent = SpawnContent(*World);
	if (!TestNotNull(TEXT("another content"), WholeContent)) return false;

	// Settled: the piers a whole Rebuild from the map lays out on another component, and Build of every deck at once on the same ground; the
	// places that whole Rebuild traced.
	auto AsWhole = [&](const FString& Case)
	{
		CSRoadBridgePiers::FPiers::FInputs In;
		In.Mirror = CSRoadBridgePiers::ViewOf(Map->GetMirror());
		In.NetworkToWorld = Network->GetActorTransform();
		In.Spacing = Network->BridgePierSpacing;
		In.MinHeight = Network->BridgePierMinHeight;
		In.PierWidth = Network->BridgePierWidth;
		In.World = World;
		In.bTrace = Network->bTraceBridgeGround;
		In.Network = Network;
		In.Content = Network->GetContent();
		In.Component = WholeContent->BridgePiers;
		TestTrue(Case + TEXT(": the mirror caught up"), Map->IsMirrorAt(Map->GetSerial()));
		TestEqual(Case + TEXT(": every note taken"), State->Piers.NumNoted(), 0);
		TestEqual(Case + TEXT(": the network's count"), Network->NumBridgePiers, State->Piers.NumPiers());
		CSRoadBridgePiers::FPiers Whole;
		TestTrue(Case + TEXT(": rebuilt whole"), Whole.Rebuild(In));
		TestEqual(Case + TEXT(": piers that differ from a whole Rebuild"), Differences(State->Piers.GetLayout().PiersInOrder(), Whole.GetLayout().PiersInOrder()), 0);
		TestEqual(Case + TEXT(": places skipped, against a whole Rebuild"), State->Piers.NumSkipped(), Whole.NumSkipped());
		TestTrue(Case + TEXT(": instances as a whole Rebuild writes them"), SameMatrices(Matrices(*Component), Matrices(*WholeContent->BridgePiers)));
		CSRoadBridgePiers::FGround Traced;
		Traced.World = World;
		Traced.NetworkToWorld = In.NetworkToWorld;
		Traced.bTrace = In.bTrace;
		Traced.Network = Network;
		Traced.Content = Network->GetContent();
		const FLayout::FGroundAt At = [Traced](FPoint Point) { return Traced(Point); };
		TestEqual(Case + TEXT(": against Build of every deck at once"), Differences(State->Piers.GetLayout(), State->Piers.GetLayout().GetSettings(), At), 0);
		const FLayoutStats& Stats = State->Piers.GetLayout().GetStats();
		AddInfo(FString::Printf(TEXT("%s: %d piers (%d places skipped) under %d elevated roads of %d, %d islands (the largest %d roads); the last layout traced %d places (%d held), a whole Rebuild %d"),
			*Case, Stats.Piers, Stats.Skipped, Stats.Elevated, Stats.Roads, Stats.Islands, Stats.LargestIsland, Stats.GroundCalls, Stats.GroundHeld, Whole.GetLayout().GetStats().GroundCalls));
		return Whole.GetLayout().GetStats().GroundCalls;
	};
	AsWhole(TEXT("built"));
	TestTrue(TEXT("built: piers"), State->Piers.NumPiers() > 0);
	TestTrue(TEXT("built: both viaducts elevated"), State->Piers.GetLayout().GetStats().Elevated >= 2);
	int32 OnSlab = 0;
	State->Piers.GetLayout().ForEachPier([&OnSlab](std::uint64_t, int, const FPier& Pier) { OnSlab += Pier.Ground > 1.0f ? 1 : 0; });
	AddInfo(FString::Printf(TEXT("built: %d piers stand on the slab"), OnSlab));

	// Dragged without edits settling: each edit built (the map updated, its roads noted), the piers as they were; then left to settle.
	auto Drag = [&](const FString& Case, std::initializer_list<double> Xs)
	{
		const TArray<FMatrix> Standing = Matrices(*Component);
		const int32 Piers = State->Piers.NumPiers();
		for (const double X : Xs)
		{
			const FString Step = FString::Printf(TEXT("%s, at %.0f cm"), *Case, X);
			const CSRoad::FRoadMapSerial SerialBefore = Map->GetSerial();
			Dragged->Spline->SetLocationAtSplinePoint(0, Placement.TransformPosition(FVector(X, -20000.0, 1200.0)), ESplineCoordinateSpace::World);
			Dragged->Spline->SetLocationAtSplinePoint(1, Placement.TransformPosition(FVector(X, 20000.0, 1200.0)), ESplineCoordinateSpace::World);
			Frames(*Network, [Network]() { return Network->IsBuilding() || Network->IsUpdatePending(); });
			TestEqual(Step + TEXT(": error"), Network->LastError, FString());
			TestTrue(Step + TEXT(": the road map updated"), Map->GetSerial() != SerialBefore);
			TestTrue(Step + TEXT(": the edit's roads noted"), State->Piers.NumNoted() > 0);
			TestTrue(Step + TEXT(": the piers stay as they were"), SameMatrices(Standing, Matrices(*Component)) && State->Piers.NumPiers() == Piers && Network->NumBridgePiers == Piers);
		}
		Frames(*Network, [&Settled]() { return !Settled(); });
		TestTrue(Case + TEXT(": settled"), Settled());
		TestFalse(Case + TEXT(": the piers moved"), SameMatrices(Standing, Matrices(*Component)));
		const int32 WholeTraced = AsWhole(Case);
		TestTrue(Case + TEXT(": fewer places traced than a whole Rebuild"), State->Piers.GetLayout().GetStats().GroundCalls < WholeTraced);
	};
	Drag(TEXT("joining"), { 3000.0, 0.0, -4500.0 });
	Drag(TEXT("parting"), { -3500.0, -2500.0 });

	// The spacing: laid out again once edits settle, nothing built.
	Network->BridgePierSpacing = 24.0f;
	Frames(*Network, [&Settled]() { return !Settled(); });
	AsWhole(TEXT("spacing"));
	// The material: on the component at the next tick.
	UMaterialInterface* Material = UMaterial::GetDefaultMaterial(MD_Surface);
	Network->BridgePierMaterial = Material;
	Frames(*Network, []() { return false; });
	TestTrue(TEXT("material: on the piers"), Component->GetMaterial(0) == Material);
	// Off: none; on again: all of them once edits settle.
	Network->bBuildBridgePiers = false;
	Frames(*Network, []() { return false; });
	TestEqual(TEXT("off: instances"), Component->GetInstanceCount(), 0);
	TestEqual(TEXT("off: the network's count"), Network->NumBridgePiers, 0);
	TestFalse(TEXT("off: nothing held"), State->Piers.IsValid());
	Network->bBuildBridgePiers = true;
	Frames(*Network, [&Settled]() { return !Settled(); });
	AsWhole(TEXT("on again"));
	TestTrue(TEXT("on again: piers"), Component->GetInstanceCount() > 0);
	// The Reground button: the same piers, every place traced again.
	Network->RegroundBridgePiers();
	const int32 WholeTraced = AsWhole(TEXT("regrounded"));
	TestEqual(TEXT("regrounded: every place traced"), State->Piers.GetLayout().GetStats().GroundCalls, WholeTraced);
	return true;
}

#endif
