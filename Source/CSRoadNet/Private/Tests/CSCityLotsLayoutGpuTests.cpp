// CityEditGpu wave 8 L8: the base laid out on the GPU (CSCityLotsLayoutGpu.h) against the CPU's layout (CSCity::LayoutLots) on the same
// inputs, with the network's Place (CSRoadNetworkActor.cpp's) and the vacant plots left out on both sides. CityEditGpu wave 9 L8: the CPU's
// layout is gone; its plots on these cases, as its last version gave them (2026-11-26, in full double precision), are in
// Tests/Data/LotsLayoutCpuGolden.json, which the GPU is compared against. CityEditGpu wave 11 L: the GPU keeps a filled plot half a Gap less
// a slack from a reserved plot (CSCityLotsLayout.usf's LAYOUT_RESERVED_SLACK), where LayoutLots kept half a Gap; the golden's plots that
// changed are the GPU's (CSCityLotsLayoutTests_TakeSlack, written out with CSCity.Test.WriteLotsLayoutGolden), the rest still the CPU's.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityLayout.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkFile.h"
#include "Dom/JsonObject.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Math/RandomStream.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
// CityEditGpu wave 11 L, for the tests only: 1 has City.LotsLayoutGpuParity take the golden's plots the reserved plots' slack changed from
// the GPU (CSCityLotsLayoutTests_TakeSlack), hold the GPU to that, and write it to Saved/CSCityTests/LotsLayoutCpuGolden.json in the
// golden's format, to be looked over before it replaces Tests/Data/LotsLayoutCpuGolden.json.
TAutoConsoleVariable<int32> CVarCSCityLotsLayoutTestsWriteGolden(TEXT("CSCity.Test.WriteLotsLayoutGolden"), 0,
	TEXT("Tests only. 1: City.LotsLayoutGpuParity takes the golden's plots the reserved plots' slack changed from the GPU, compares against that ")
	TEXT("and writes it to Saved/CSCityTests/LotsLayoutCpuGolden.json."));

// How much less than half a Gap the GPU keeps a filled plot from a reserved plot (cm): CSCityLotsLayout.usf's LAYOUT_RESERVED_SLACK.
constexpr double CSCityLotsLayoutTests_ReservedSlack = 0.25;

// A road line (world cm) through Corners, each straight stretch sampled about 2 m apart (as the network samples its curves), both sides.
CSCity::FRoadLine CSCityLotsLayoutTests_Line(uint64 Id, TConstArrayView<FVector> Corners, double HalfWidth = 500.0)
{
	CSCity::FRoadLine Line;
	Line.Id = Id;
	Line.Group = Id;
	Line.HalfWidth = HalfWidth;
	Line.Setback = 300.0;
	for (int32 I = 0; I + 1 < Corners.Num(); I++)
	{
		const int32 Steps = FMath::Max(1, FMath::CeilToInt32(FVector::Dist2D(Corners[I], Corners[I + 1]) / 200.0));
		for (int32 S = I == 0 ? 0 : 1; S <= Steps; S++) Line.Points.Add(FMath::Lerp(Corners[I], Corners[I + 1], double(S) / Steps));
	}
	return Line;
}

// A cubic Bezier (world cm) sampled in 48 even steps of its parameter.
CSCity::FRoadLine CSCityLotsLayoutTests_Curve(uint64 Id, const FVector& A, const FVector& B, const FVector& C, const FVector& D)
{
	CSCity::FRoadLine Line;
	Line.Id = Id;
	Line.Group = Id;
	Line.HalfWidth = 500.0;
	Line.Setback = 300.0;
	for (int32 S = 0; S <= 48; S++)
	{
		const double T = S / 48.0;
		const double U = 1.0 - T;
		Line.Points.Add(A * (U * U * U) + B * (3.0 * U * U * T) + C * (3.0 * U * T * T) + D * (T * T * T));
	}
	return Line;
}

// One case: anchors, roads, reserved plots, the settings, Place's terrain, transform and plinth, vacancy.
struct FCSCityLotsLayoutTests_Case
{
	FString Name;
	TArray<CSCity::FRoadLine> Anchors;
	TArray<CSCity::FRoadLine> Roads;
	TArray<CSCity::FPolygon> Reserved;
	CSCity::FLotSettings Settings;
	TSharedPtr<CSRoad::FSavedTerrain> Terrain;
	FTransform NetworkToWorld = FTransform::Identity;
	bool bPlinth = false;
	double Vacancy = 0.0;
};

// Roads that are their own anchors too (each line both: plots along it, other roads' plots stop short of it).
void CSCityLotsLayoutTests_Add(FCSCityLotsLayoutTests_Case& Case, const CSCity::FRoadLine& Line)
{
	Case.Anchors.Add(Line);
	Case.Roads.Add(Line);
}

// The CPU's plots on each case (by its name), as CSCity::LayoutLots gave them with the network's Place, less the vacant ones, by id: read from
// Tests/Data/LotsLayoutCpuGolden.json (written 2026-11-26 by the CPU's last version). What could not be read into OutError.
TMap<FString, TArray<CSCity::FLot>> CSCityLotsLayoutTests_Frozen(FString& OutError)
{
	TMap<FString, TArray<CSCity::FLot>> Out;
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("PCGPlugins"));
	if (!Plugin)
	{
		OutError = TEXT("the PCGPlugins plugin not found");
		return Out;
	}
	const FString Path = FPaths::Combine(Plugin->GetBaseDir(), TEXT("Source"), TEXT("CSRoadNet"), TEXT("Private"), TEXT("Tests"), TEXT("Data"), TEXT("LotsLayoutCpuGolden.json"));
	FString Text;
	TSharedPtr<FJsonObject> Root;
	if (!FFileHelper::LoadFileToString(Text, *Path) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root.IsValid())
	{
		OutError = FString::Printf(TEXT("%s not read"), *Path);
		return Out;
	}
	auto Numbers = [](const TSharedPtr<FJsonObject>& Object, const TCHAR* Field)
	{
		TArray<double> Values;
		const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
		if (Object->TryGetArrayField(Field, Array)) for (const TSharedPtr<FJsonValue>& Value : *Array) Values.Add(Value->AsNumber());
		return Values;
	};
	const TArray<TSharedPtr<FJsonValue>>* Cases = nullptr;
	if (!Root->TryGetArrayField(TEXT("cases"), Cases)) return Out;
	for (const TSharedPtr<FJsonValue>& CaseValue : *Cases)
	{
		const TSharedPtr<FJsonObject> Case = CaseValue->AsObject();
		const TArray<TSharedPtr<FJsonValue>>* Lots = nullptr;
		if (!Case.IsValid() || !Case->TryGetArrayField(TEXT("lots"), Lots)) continue;
		TArray<CSCity::FLot>& Into = Out.Add(Case->GetStringField(TEXT("name")));
		for (const TSharedPtr<FJsonValue>& LotValue : *Lots)
		{
			const TSharedPtr<FJsonObject> Object = LotValue->AsObject();
			if (!Object.IsValid()) continue;
			const TArray<double> Corners = Numbers(Object, TEXT("corners"));
			const TArray<double> Centre = Numbers(Object, TEXT("centre"));
			const TArray<double> Front = Numbers(Object, TEXT("front"));
			const TArray<double> Sizes = Numbers(Object, TEXT("sizes"));
			const TArray<double> Heights = Numbers(Object, TEXT("heights"));
			const TArray<double> Drops = Numbers(Object, TEXT("drops"));
			if (Centre.Num() != 2 || Front.Num() != 2 || Sizes.Num() != 2 || Heights.Num() != 4 || Drops.Num() != 3 || Corners.Num() % 2 != 0)
			{
				OutError = FString::Printf(TEXT("%s: a plot of case %s not whole"), *Path, *Case->GetStringField(TEXT("name")));
				continue;
			}
			CSCity::FLot& Lot = Into.AddDefaulted_GetRef();
			Lot.Id = FParse::HexNumber64(*Object->GetStringField(TEXT("id")));
			for (int32 K = 0; K + 1 < Corners.Num(); K += 2) Lot.Corners.Add(FVector2D(Corners[K], Corners[K + 1]));
			Lot.Centre = FVector2D(Centre[0], Centre[1]);
			Lot.Front = FVector2D(Front[0], Front[1]);
			Lot.Width = Sizes[0];
			Lot.Depth = Sizes[1];
			Lot.Base = Heights[0];
			Lot.Height = Heights[1];
			Lot.FrontHeightStart = Heights[2];
			Lot.FrontHeightEnd = Heights[3];
			Lot.FrontRoom = Object->GetNumberField(TEXT("room"));
			Lot.Drop = Drops[0];
			Lot.DropX = Drops[1];
			Lot.DropY = Drops[2];
		}
	}
	return Out;
}

// The same on the GPU (a run of its own), waited for.
TArray<CSCity::FLot> CSCityLotsLayoutTests_Gpu(const FCSCityLotsLayoutTests_Case& Case, CSCity::FLotsLayoutStats& OutStats)
{
	CSCity::FLotsLayoutPlace Place;
	Place.Terrain = Case.Terrain.Get();
	Place.KeepTerrain = Case.Terrain;
	Place.NetworkToWorld = Case.NetworkToWorld;
	Place.bPlinth = Case.bPlinth;
	TArray<CSCity::FLot> Out;
	CSCity::StartLotsLayoutRun(Case.Anchors, Case.Roads, Case.Reserved, Case.Settings, Case.Vacancy, Place, [&Out, &OutStats](TArray<CSCity::FLot>&& Lots, const CSCity::FLotsLayoutStats& Stats)
	{
		Out = MoveTemp(Lots);
		OutStats = Stats;
	});
	CSMeshWrite::LandMeshWrites();
	return Out;
}

// How far two plots lie apart: the most of their corners (as sets), middles, sizes and heights (cm); the drops' slopes times 1000. Fronts
// pointing more than 1e-4 apart (cos) or a different number of corners: past any tolerance.
double CSCityLotsLayoutTests_Gap(const CSCity::FLot& A, const CSCity::FLot& B)
{
	if (A.Corners.Num() != B.Corners.Num() || A.Front.GetSafeNormal().Dot(B.Front.GetSafeNormal()) < 1.0 - 1e-4) return TNumericLimits<double>::Max();
	double Most = 0.0;
	for (const FVector2D& Corner : A.Corners)
	{
		double Nearest = TNumericLimits<double>::Max();
		for (const FVector2D& Other : B.Corners) Nearest = FMath::Min(Nearest, FVector2D::Distance(Corner, Other));
		Most = FMath::Max(Most, Nearest);
	}
	Most = FMath::Max(Most, FVector2D::Distance(A.Centre, B.Centre));
	for (const double D : { A.Width - B.Width, A.Depth - B.Depth, A.Base - B.Base, A.Height - B.Height, A.FrontHeightStart - B.FrontHeightStart, A.FrontHeightEnd - B.FrontHeightEnd,
		A.FrontRoom - B.FrontRoom, A.Drop - B.Drop, (A.DropX - B.DropX) * 1000.0, (A.DropY - B.DropY) * 1000.0 }) Most = FMath::Max(Most, FMath::Abs(D));
	return Most;
}

// How near a point comes to a convex polygon (0 inside; LayoutLots' Distance), and two convex polygons to each other (0 overlapping; what
// LayoutLots' Apart holds against its gap: the least of each one's corners to the other's sides).
double CSCityLotsLayoutTests_PointDistance(const CSCity::FPolygon& Polygon, const FVector2D& Point)
{
	if (CSCity::Contains(Polygon, Point)) return 0.0;
	double Least = TNumericLimits<double>::Max();
	for (int32 I = 0; I < Polygon.Num(); I++) Least = FMath::Min(Least, FVector2D::Distance(Point, FMath::ClosestPointOnSegment2D(Point, Polygon[I], Polygon[(I + 1) % Polygon.Num()])));
	return Least;
}

double CSCityLotsLayoutTests_ApartDistance(const CSCity::FPolygon& A, const CSCity::FPolygon& B)
{
	if (CSCity::Overlap(A, B)) return 0.0;
	double Least = TNumericLimits<double>::Max();
	for (const CSCity::FPolygon* From : { &A, &B })
	{
		const CSCity::FPolygon& To = From == &A ? B : A;
		for (const FVector2D& P : *From) for (int32 I = 0; I < To.Num(); I++) Least = FMath::Min(Least, FVector2D::Distance(P, FMath::ClosestPointOnSegment2D(P, To[I], To[(I + 1) % To.Num()])));
	}
	return Least;
}

// Two plots of the same front: four corners each, as wide (within half a centimetre), two corners of one each within half a centimetre of
// one of the other's.
bool CSCityLotsLayoutTests_SameFront(const CSCity::FLot& A, const CSCity::FLot& B)
{
	if (A.Corners.Num() != 4 || B.Corners.Num() != 4 || FMath::Abs(A.Width - B.Width) > 0.5) return false;
	int32 Shared = 0;
	for (const FVector2D& Corner : A.Corners)
	{
		for (const FVector2D& Other : B.Corners)
		{
			if (FVector2D::Distance(Corner, Other) > 0.5) continue;
			Shared++;
			break;
		}
	}
	return Shared >= 2;
}

// A pair the two sides cut short differently on a threshold: with bFill, the same front (CSCityLotsLayoutTests_SameFront), and the deeper of
// the two on the CPU's doubles (the CPU's plot, its back corners moved back to the GPU's depth when that is deeper) within
// CSCityLotsLayoutTests_FlipBound of a threshold Shrink or the give-way tests: a reserved plot half a Gap less the slack away (the GPU's
// Shrink, as Apart measures it; LayoutLots' ReservedGap was half a Gap, the golden's plots that differ by the slack are the GPU's), a road
// point at its clearance (half its setback from its edge), another plot a Gap less a centimetre away (RivalGap). The GPU's floats place a
// plot's sides here to about 0.01 cm, so a shape that near its threshold can go either way: the side that took it kept the deeper plot, the
// other cut it short. Anything else is a real difference. What decided it and its margin (the deeper shape's distance less the threshold,
// signed) into Why; whether that threshold was a reserved plot's into bOutReserved.
constexpr double CSCityLotsLayoutTests_FlipBound = 0.05;

bool CSCityLotsLayoutTests_Flip(const FCSCityLotsLayoutTests_Case& Case, const TArray<CSCity::FLot>& CpuLots, const CSCity::FLot& Cpu, const CSCity::FLot& Gpu, FString& Why,
	bool& bOutReserved)
{
	bOutReserved = false;
	if (!Case.Settings.bFill || !CSCityLotsLayoutTests_SameFront(Cpu, Gpu)) return false;
	// The deeper shape: the CPU's back corners (the two furthest from its road) moved back by how much deeper the GPU's plot is.
	const FVector2D Back = -Cpu.Front.GetSafeNormal();
	CSCity::FPolygon Deeper = Cpu.Corners;
	TArray<int32> ByDepth = { 0, 1, 2, 3 };
	ByDepth.Sort([&Cpu, &Back](int32 L, int32 R) { return Cpu.Corners[L].Dot(Back) > Cpu.Corners[R].Dot(Back); });
	const double More = FMath::Max(Gpu.Depth - Cpu.Depth, 0.0);
	Deeper[ByDepth[0]] += Back * More;
	Deeper[ByDepth[1]] += Back * More;
	// The threshold it lies nearest.
	double Margin = TNumericLimits<double>::Max();
	auto Consider = [&Margin, &Why, &bOutReserved](double Signed, const FString& What, bool bReserved)
	{
		if (FMath::Abs(Signed) >= FMath::Abs(Margin)) return;
		Margin = Signed;
		Why = What;
		bOutReserved = bReserved;
	};
	const double ReservedGap = FMath::Max(Case.Settings.Gap * 0.5 - CSCityLotsLayoutTests_ReservedSlack, 0.0);
	const double RivalGap = FMath::Max(Case.Settings.Gap - 1.0, 0.0);
	for (int32 R = 0; R < Case.Reserved.Num(); R++) if (Case.Reserved[R].Num() >= 3) Consider(CSCityLotsLayoutTests_ApartDistance(Case.Reserved[R], Deeper) - ReservedGap, FString::Printf(TEXT("reserved plot %d, half a Gap less the slack"), R), true);
	for (const CSCity::FRoadLine& Road : Case.Roads)
	{
		const double Reach = Road.HalfWidth + (Road.Setback >= 0.0 ? Road.Setback : Case.Settings.Setback) * 0.5;
		for (int32 I = 0; I + 1 < Road.Points.Num(); I++)
		{
			// LayoutLots' points along the segment (a metre or less apart), both its ends.
			const FVector2D A(Road.Points[I]);
			const FVector2D B(Road.Points[I + 1]);
			const int32 Steps = FMath::Max(1, FMath::CeilToInt32(FVector2D::Distance(A, B) / 100.0));
			for (int32 K = 0; K <= Steps; K++) Consider(CSCityLotsLayoutTests_PointDistance(Deeper, FMath::Lerp(A, B, double(K) / Steps)) - Reach, FString::Printf(TEXT("road %llu's clearance"), Road.Id), false);
		}
	}
	for (const CSCity::FLot& Rival : CpuLots) if (Rival.Id != Cpu.Id) Consider(CSCityLotsLayoutTests_ApartDistance(Rival.Corners, Deeper) - RivalGap, FString::Printf(TEXT("plot %llx, a Gap less a centimetre"), Rival.Id), false);
	Why = FString::Printf(TEXT("%s, margin %+.3g cm"), *Why, Margin);
	const bool bFlip = FMath::Abs(Margin) <= CSCityLotsLayoutTests_FlipBound;
	if (!bFlip) bOutReserved = false;
	return bFlip;
}

// What a comparison found: plots only one side has, the pairs that went either way on a threshold (CSCityLotsLayoutTests_Flip) and of those
// the ones on a reserved plot's, the most any other pair matched lies apart, the GPU's counts.
struct FCSCityLotsLayoutTests_Result
{
	int32 Cpu = 0;
	int32 Gpu = 0;
	int32 OnlyCpu = 0;
	int32 OnlyGpu = 0;
	int32 Flips = 0;
	int32 ReservedFlips = 0;
	double Most = 0.0;
	CSCity::FLotsLayoutStats Stats;
	TArray<FString> Notes;
};

// The CPU's plots against the GPU's (CSCityLotsLayoutTests_Gpu's, with its counts).
FCSCityLotsLayoutTests_Result CSCityLotsLayoutTests_Compare(const FCSCityLotsLayoutTests_Case& Case, const TArray<CSCity::FLot>& Cpu, const TArray<CSCity::FLot>& Gpu,
	const CSCity::FLotsLayoutStats& Stats)
{
	FCSCityLotsLayoutTests_Result Result;
	Result.Stats = Stats;
	Result.Cpu = Cpu.Num();
	Result.Gpu = Gpu.Num();
	TMap<uint64, const CSCity::FLot*> ById;
	for (const CSCity::FLot& Lot : Gpu) ById.Add(Lot.Id, &Lot);
	for (const CSCity::FLot& Lot : Cpu)
	{
		const CSCity::FLot* Other = nullptr;
		if (!ById.RemoveAndCopyValue(Lot.Id, Other))
		{
			Result.OnlyCpu++;
			if (Result.Notes.Num() < 12) Result.Notes.Add(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) only on the CPU"), *Case.Name, Lot.Id, Lot.Centre.X, Lot.Centre.Y));
			continue;
		}
		const double Gap = CSCityLotsLayoutTests_Gap(Lot, *Other);
		FString Why;
		bool bReserved = false;
		if (Gap > 0.5 && CSCityLotsLayoutTests_Flip(Case, Cpu, Lot, *Other, Why, bReserved))
		{
			// Every flip logged, past the notes' room too.
			Result.Flips++;
			Result.ReservedFlips += bReserved ? 1 : 0;
			Result.Notes.Add(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) went either way on a threshold (%s): CPU %.1f x %.1f, GPU %.1f x %.1f"), *Case.Name, Lot.Id, Lot.Centre.X,
				Lot.Centre.Y, *Why, Lot.Width, Lot.Depth, Other->Width, Other->Depth));
			continue;
		}
		if (Gap > 0.5 && Result.Notes.Num() < 12) Result.Notes.Add(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) %.3f cm apart (CPU %.1f x %.1f, GPU %.1f x %.1f; nearest threshold %s)"), *Case.Name, Lot.Id,
			Lot.Centre.X, Lot.Centre.Y, Gap, Lot.Width, Lot.Depth, Other->Width, Other->Depth, Why.IsEmpty() ? TEXT("not looked for") : *Why));
		Result.Most = FMath::Max(Result.Most, Gap);
	}
	for (const TPair<uint64, const CSCity::FLot*>& Left : ById)
	{
		Result.OnlyGpu++;
		if (Result.Notes.Num() < 12) Result.Notes.Add(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) only on the GPU"), *Case.Name, Left.Key, Left.Value->Centre.X, Left.Value->Centre.Y));
	}
	return Result;
}

// CityEditGpu wave 11 L, the golden written out (CSCity.Test.WriteLotsLayoutGolden): the plots the reserved plots' slack changed, taken into
// InOutGolden from the GPU's; every other plot left as the CPU gave it. The slack only lets Shrink keep a plot deeper (its tries are of
// one front, deeper shapes holding shallower ones), so taken, each logged into Notes:
//  - A plot of the same front on both sides more than half a centimetre apart, the GPU's deeper and lying from half a Gap less the slack to
//    half a Gap off a reserved plot (CSCityLotsLayoutTests_FlipBound either way): Shrink stopping the slack nearer, or a tie at half a Gap
//    the CPU took as too near. One only the GPU has, lying there: such a tie the CPU took as too near at any depth.
//  - Then, as the give-way has it (against the deeper shapes drawn before it): a plot of the same front more than half a centimetre apart,
//    the GPU's shallower and a Gap less a centimetre (within the bound) off one taken above; one only the CPU has, nearer one taken above
//    than that (no room left to come forward into).
// What is left differs as it did, and the comparison after holds it to the same bounds. How many were taken.
int32 CSCityLotsLayoutTests_TakeSlack(const FCSCityLotsLayoutTests_Case& Case, TArray<CSCity::FLot>& InOutGolden, const TArray<CSCity::FLot>& Gpu, TArray<FString>& Notes)
{
	if (!Case.Settings.bFill) return 0;
	const double Bound = CSCityLotsLayoutTests_FlipBound;
	const double Low = FMath::Max(Case.Settings.Gap * 0.5 - CSCityLotsLayoutTests_ReservedSlack, 0.0) - Bound;
	const double High = Case.Settings.Gap * 0.5 + Bound;
	const double RivalGap = FMath::Max(Case.Settings.Gap - 1.0, 0.0);
	// How near a shape comes to the reserved plots, and which.
	auto NearestReserved = [&Case](const CSCity::FPolygon& Shape, int32& OutWhich)
	{
		double Least = TNumericLimits<double>::Max();
		OutWhich = INDEX_NONE;
		for (int32 R = 0; R < Case.Reserved.Num(); R++)
		{
			if (Case.Reserved[R].Num() < 3) continue;
			const double Apart = CSCityLotsLayoutTests_ApartDistance(Case.Reserved[R], Shape);
			if (Apart >= Least) continue;
			Least = Apart;
			OutWhich = R;
		}
		return Least;
	};
	TMap<uint64, const CSCity::FLot*> GpuById;
	for (const CSCity::FLot& Lot : Gpu) GpuById.Add(Lot.Id, &Lot);
	TSet<uint64> CpuIds;
	for (const CSCity::FLot& Lot : InOutGolden) CpuIds.Add(Lot.Id);
	TArray<const CSCity::FLot*> Taken;
	for (CSCity::FLot& Lot : InOutGolden)
	{
		const CSCity::FLot* const* Found = GpuById.Find(Lot.Id);
		if (!Found) continue;
		const CSCity::FLot& Other = **Found;
		if (CSCityLotsLayoutTests_Gap(Lot, Other) <= 0.5 || !CSCityLotsLayoutTests_SameFront(Lot, Other) || Other.Depth <= Lot.Depth) continue;
		int32 Which = INDEX_NONE;
		const double Apart = NearestReserved(Other.Corners, Which);
		if (Apart < Low || Apart > High) continue;
		Notes.Add(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) taken from the GPU, deeper by the slack (reserved plot %d %.4f cm off): CPU %.2f x %.2f, GPU %.2f x %.2f"), *Case.Name,
			Lot.Id, Lot.Centre.X, Lot.Centre.Y, Which, Apart, Lot.Width, Lot.Depth, Other.Width, Other.Depth));
		Lot = Other;
		Taken.Add(&Other);
	}
	for (const CSCity::FLot& Other : Gpu)
	{
		if (CpuIds.Contains(Other.Id)) continue;
		int32 Which = INDEX_NONE;
		const double Apart = NearestReserved(Other.Corners, Which);
		if (Apart < Low || Apart > High) continue;
		Notes.Add(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) taken from the GPU, only there (reserved plot %d %.4f cm off): %.2f x %.2f"), *Case.Name, Other.Id, Other.Centre.X,
			Other.Centre.Y, Which, Apart, Other.Width, Other.Depth));
		InOutGolden.Add(Other);
		Taken.Add(&Other);
	}
	int32 Count = Taken.Num();
	if (Count == 0) return 0;
	TSet<uint64> TakenIds;
	for (const CSCity::FLot* Lot : Taken) TakenIds.Add(Lot->Id);
	// How near a shape comes to the plots taken above (the GPU's), and which.
	auto NearestTaken = [&Taken](const CSCity::FPolygon& Shape, uint64& OutWhich)
	{
		double Least = TNumericLimits<double>::Max();
		OutWhich = 0;
		for (const CSCity::FLot* Lot : Taken)
		{
			const double Apart = CSCityLotsLayoutTests_ApartDistance(Lot->Corners, Shape);
			if (Apart >= Least) continue;
			Least = Apart;
			OutWhich = Lot->Id;
		}
		return Least;
	};
	for (int32 L = InOutGolden.Num() - 1; L >= 0; L--)
	{
		if (TakenIds.Contains(InOutGolden[L].Id)) continue;
		const CSCity::FLot* const* Found = GpuById.Find(InOutGolden[L].Id);
		uint64 Which = 0;
		if (!Found)
		{
			const double Apart = NearestTaken(InOutGolden[L].Corners, Which);
			if (Apart >= RivalGap + Bound) continue;
			Notes.Add(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) left out as on the GPU, plot %llx taken above %.4f cm off"), *Case.Name, InOutGolden[L].Id, InOutGolden[L].Centre.X,
				InOutGolden[L].Centre.Y, Which, Apart));
			InOutGolden.RemoveAt(L);
			Count++;
			continue;
		}
		const CSCity::FLot& Other = **Found;
		CSCity::FLot& Lot = InOutGolden[L];
		if (CSCityLotsLayoutTests_Gap(Lot, Other) <= 0.5 || !CSCityLotsLayoutTests_SameFront(Lot, Other) || Other.Depth >= Lot.Depth) continue;
		const double Apart = NearestTaken(Other.Corners, Which);
		if (FMath::Abs(Apart - RivalGap) > Bound) continue;
		Notes.Add(FString::Printf(TEXT("%s: plot %llx at (%.1f, %.1f) taken from the GPU, giving way to plot %llx taken above (%.4f cm off): CPU %.2f x %.2f, GPU %.2f x %.2f"), *Case.Name,
			Lot.Id, Lot.Centre.X, Lot.Centre.Y, Which, Apart, Lot.Width, Lot.Depth, Other.Width, Other.Depth));
		Lot = Other;
		Count++;
	}
	InOutGolden.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Id < B.Id; });
	return Count;
}

// The golden as CSCityLotsLayoutTests_Frozen reads it and LayoutLots' freeze wrote it (2026-11-26: tabs, a plot a line, its numbers %.17g):
// the cases in their order, each one's plots by id.
FString CSCityLotsLayoutTests_GoldenJson(TConstArrayView<TPair<FString, TArray<CSCity::FLot>>> Cases)
{
	auto Number = [](double Value) { return FString::Printf(TEXT("%.17g"), Value); };
	auto Point = [&Number](const FVector2D& P) { return Number(P.X) + TEXT(", ") + Number(P.Y); };
	FString Json = TEXT("{\n\t\"cases\": [\n");
	for (int32 C = 0; C < Cases.Num(); C++)
	{
		const TArray<CSCity::FLot>& Lots = Cases[C].Value;
		Json += FString::Printf(TEXT("\t\t{ \"name\": \"%s\", \"lots\": [\n"), *Cases[C].Key);
		for (int32 L = 0; L < Lots.Num(); L++)
		{
			const CSCity::FLot& Lot = Lots[L];
			FString Corners;
			for (int32 K = 0; K < Lot.Corners.Num(); K++) Corners += (K > 0 ? TEXT(", ") : TEXT("")) + Point(Lot.Corners[K]);
			Json += FString::Printf(TEXT("\t\t\t{ \"id\": \"%016llx\", \"corners\": [%s], \"centre\": [%s], \"front\": [%s], \"sizes\": [%s, %s], \"heights\": [%s, %s, %s, %s], \"room\": %s, \"drops\": [%s, %s, %s] }%s\n"),
				Lot.Id, *Corners, *Point(Lot.Centre), *Point(Lot.Front), *Number(Lot.Width), *Number(Lot.Depth), *Number(Lot.Base), *Number(Lot.Height), *Number(Lot.FrontHeightStart),
				*Number(Lot.FrontHeightEnd), *Number(Lot.FrontRoom), *Number(Lot.Drop), *Number(Lot.DropX), *Number(Lot.DropY), L + 1 < Lots.Num() ? TEXT(",") : TEXT(""));
		}
		Json += FString::Printf(TEXT("\t\t] }%s\n"), C + 1 < Cases.Num() ? TEXT(",") : TEXT(""));
	}
	Json += TEXT("\t]\n}\n");
	return Json;
}

// A smooth hill (Unity metres) over 1 km each way, its heights as R16 over 0..40 m; the world map the same, coarser, over 4 km.
TSharedPtr<CSRoad::FSavedTerrain> CSCityLotsLayoutTests_Terrain()
{
	const TSharedPtr<CSRoad::FSavedTerrain> Terrain = MakeShared<CSRoad::FSavedTerrain>();
	auto Fill = [](CSRoad::FSavedTerrain::FMap& Map, int32 Side, float Offset, float Size)
	{
		Map.Width = Side;
		Map.Height = Side;
		Map.Offset = CSRoad::float2(Offset, Offset);
		Map.Size = CSRoad::float2(Size, Size);
		Map.Data.SetNum(Side * Side);
		for (int32 Y = 0; Y < Side; Y++)
		{
			for (int32 X = 0; X < Side; X++)
			{
				const double UX = Offset + (X + 0.5) * Size / Side;
				const double UZ = Offset + (Y + 0.5) * Size / Side;
				const double Height = 12.0 + 0.02 * UX - 0.01 * UZ + 2.5 * FMath::Sin(UX / 60.0) * FMath::Cos(UZ / 45.0);
				Map.Data[Y * Side + X] = uint16(FMath::Clamp(FMath::RoundToInt32(Height / 40.0 * 65535.0), 0, 65535));
			}
		}
	};
	Fill(Terrain->Playable, 256, -500.0f, 1000.0f);
	Fill(Terrain->World, 128, -2000.0f, 4000.0f);
	Terrain->HeightScaleOffset = CSRoad::float2(40.0f, 0.0f);
	Terrain->Serial = 0;
	return Terrain;
}

// The terrain's world z under a world point (identity transform).
double CSCityLotsLayoutTests_GroundAt(const CSRoad::FSavedTerrain& Terrain, double X, double Y)
{
	return Terrain.Sample(CSRoad::float3(static_cast<float>(X / 100.0), 0.0f, static_cast<float>(-Y / 100.0))) * 100.0;
}

// Ten small networks with their tricky parts, then a fixed random one.
TArray<FCSCityLotsLayoutTests_Case> CSCityLotsLayoutTests_Cases()
{
	TArray<FCSCityLotsLayoutTests_Case> Cases;
	CSCity::FLotSettings Settings;
	Settings.Seed = 7;
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("straight");
		Case.Settings = Settings;
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(11, { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) }));
	}
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("straight, not filled");
		Case.Settings = Settings;
		Case.Settings.bFill = false;
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(12, { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) }));
	}
	for (const double Apart : { 3000.0, 7000.0 })
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = FString::Printf(TEXT("parallel %.0f m"), Apart / 100.0);
		Case.Settings = Settings;
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(21, { FVector(0.0, 0.0, 0.0), FVector(16000.0, 0.0, 0.0) }));
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(22, { FVector(0.0, Apart, 0.0), FVector(16000.0, Apart, 0.0) }));
	}
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("cross and tee");
		Case.Settings = Settings;
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(31, { FVector(-10000.0, 0.0, 0.0), FVector(10000.0, 0.0, 0.0) }));
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(32, { FVector(0.0, -10000.0, 0.0), FVector(0.0, 10000.0, 0.0) }));
		// A tee: a road ending on the first one, 60 m along.
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(33, { FVector(6000.0, 0.0, 0.0), FVector(6000.0, 8000.0, 0.0) }));
	}
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("curve and dead end");
		Case.Settings = Settings;
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Curve(41, FVector(0.0, 0.0, 0.0), FVector(6000.0, 0.0, 0.0), FVector(10000.0, 4000.0, 0.0), FVector(12000.0, 12000.0, 0.0)));
		// A dead end off it, 35 m long.
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(42, { FVector(3000.0, 0.0, 0.0), FVector(3000.0, -3500.0, 0.0) }, 300.0));
	}
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("reserved");
		Case.Settings = Settings;
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(51, { FVector(0.0, 0.0, 0.0), FVector(20000.0, 0.0, 0.0) }));
		Case.Reserved.Add({ FVector2D(4000.0, 900.0), FVector2D(6500.0, 900.0), FVector2D(6500.0, 3000.0), FVector2D(4000.0, 3000.0) });
		Case.Reserved.Add({ FVector2D(12000.0, -2600.0), FVector2D(13400.0, -900.0), FVector2D(12400.0, -400.0), FVector2D(11200.0, -1500.0) });
	}
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("plinth, sloped road, no terrain");
		Case.Settings = Settings;
		Case.bPlinth = true;
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(61, { FVector(0.0, 0.0, 0.0), FVector(10000.0, 0.0, 800.0), FVector(18000.0, 3000.0, 300.0) }));
	}
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("terrain");
		Case.Settings = Settings;
		Case.Terrain = CSCityLotsLayoutTests_Terrain();
		// On the ground, then 6 m above it for a stretch (a bridge: no plots there).
		TArray<FVector> Points;
		for (int32 S = 0; S <= 100; S++)
		{
			const double X = -8000.0 + S * 160.0;
			const double Y = 1500.0;
			Points.Add(FVector(X, Y, CSCityLotsLayoutTests_GroundAt(*Case.Terrain, X, Y) + (S >= 60 && S <= 75 ? 600.0 : 0.0)));
		}
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(71, Points));
	}
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("terrain, plinth, turned network");
		Case.Settings = Settings;
		Case.Terrain = CSCityLotsLayoutTests_Terrain();
		Case.bPlinth = true;
		Case.NetworkToWorld = FTransform(FRotator(0.0, 30.0, 0.0), FVector(1234.0, -567.0, 80.0));
		TArray<FVector> Points;
		for (int32 S = 0; S <= 60; S++)
		{
			const double X = -5000.0 + S * 170.0;
			const double Y = -2000.0 + S * 40.0;
			// The road on the network's ground: the terrain's height under it, as GroundAt has it.
			const FVector Local = Case.NetworkToWorld.InverseTransformPosition(FVector(X, Y, 0.0));
			const double Height = Case.Terrain->Sample(CSRoad::float3(static_cast<float>(Local.X / 100.0), 0.0f, static_cast<float>(-Local.Y / 100.0)));
			Points.Add(FVector(X, Y, Case.NetworkToWorld.TransformPosition(FVector(Local.X, Local.Y, Height * 100.0)).Z));
		}
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(81, Points));
	}
	{
		FCSCityLotsLayoutTests_Case& Case = Cases.AddDefaulted_GetRef();
		Case.Name = TEXT("vacancy 0.3");
		Case.Settings = Settings;
		Case.Vacancy = 0.3;
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(91, { FVector(0.0, 0.0, 0.0), FVector(30000.0, 0.0, 0.0) }));
		CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(92, { FVector(0.0, 4500.0, 0.0), FVector(30000.0, 4500.0, 0.0) }));
	}
	return Cases;
}

// A fixed random network: a jittered grid of streets 70 to 130 m apart over 600 m, some of them bent, a few reserved plots.
FCSCityLotsLayoutTests_Case CSCityLotsLayoutTests_Random()
{
	FCSCityLotsLayoutTests_Case Case;
	Case.Name = TEXT("random");
	Case.Settings.Seed = 3;
	FRandomStream Random(20261123);
	uint64 Id = 1000;
	for (int32 Axis = 0; Axis < 2; Axis++)
	{
		double At = Random.FRandRange(0.0, 3000.0);
		while (At < 60000.0)
		{
			const double Bend = Random.FRandRange(-1500.0, 1500.0);
			const double Start = Random.FRandRange(-2000.0, 4000.0);
			const double End = 60000.0 - Random.FRandRange(-2000.0, 4000.0);
			const double Middle = Random.FRandRange(Start + 10000.0, End - 10000.0);
			auto P = [Axis](double Along, double Across) { return Axis == 0 ? FVector(Along, Across, 0.0) : FVector(Across, Along, 0.0); };
			CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(Id++, { P(Start, At), P(Middle, At + Bend), P(End, At + Bend * 0.5) }, Random.FRandRange(300.0, 700.0)));
			At += Random.FRandRange(7000.0, 13000.0);
		}
	}
	for (int32 R = 0; R < 6; R++)
	{
		const FVector2D Middle(Random.FRandRange(5000.0, 55000.0), Random.FRandRange(5000.0, 55000.0));
		const FVector2D Half(Random.FRandRange(600.0, 1800.0), Random.FRandRange(600.0, 1800.0));
		Case.Reserved.Add({ Middle - Half, FVector2D(Middle.X + Half.X, Middle.Y - Half.Y), Middle + Half, FVector2D(Middle.X - Half.X, Middle.Y + Half.Y) });
	}
	return Case;
}
}

// Each small case: the same plots by id on both sides (the CPU's frozen), each within half a centimetre but at most one that went either way
// on a threshold (CSCityLotsLayoutTests_Flip, logged), none on a reserved plot's; none left out at a limit. The random network: at most 0.5%
// of the plots on one side only and 1% that went either way on a threshold, none on a reserved plot's, the rest within 2 cm (every difference
// logged). 11-24: the random network's two plots that differed (one deeper on each side) were both a reserved plot's corner exactly half a
// Gap from the plot's side (Fit's stretch taken ends there): LayoutLots' doubles 100 +2.8e-13 and 100 -2.7e-13 cm, the GPU's floats the
// other way; since wave 11 L the GPU keeps such a plot (half a Gap less the slack lies well clear of it) and the golden has the GPU's. With
// CSCity.Test.WriteLotsLayoutGolden 1: the golden taken from the GPU where the slack changed it (CSCityLotsLayoutTests_TakeSlack, every plot
// taken logged), held to the same, and written out.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsLayoutGpuParityTest, "PCGPlugins.CSRoadNet.City.LotsLayoutGpuParity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsLayoutGpuParityTest::RunTest(const FString& Parameters)
{
	FString Error;
	const TMap<FString, TArray<CSCity::FLot>> Frozen = CSCityLotsLayoutTests_Frozen(Error);
	if (!TestTrue(FString::Printf(TEXT("the CPU's plots read (%s)"), *Error), Error.IsEmpty() && Frozen.Num() > 0)) return false;
	const bool bWrite = CVarCSCityLotsLayoutTestsWriteGolden.GetValueOnGameThread() != 0;
	// The golden each case is held to (with bWrite, as CSCityLotsLayoutTests_TakeSlack leaves it), in the cases' order; the plots taken.
	TArray<TPair<FString, TArray<CSCity::FLot>>> Golden;
	int32 Taken = 0;
	auto Run = [&](const FCSCityLotsLayoutTests_Case& Case, const TArray<CSCity::FLot>& Cpu)
	{
		CSCity::FLotsLayoutStats Stats;
		const TArray<CSCity::FLot> Gpu = CSCityLotsLayoutTests_Gpu(Case, Stats);
		TArray<CSCity::FLot>& Held = Golden.Emplace_GetRef(Case.Name, Cpu).Value;
		if (bWrite)
		{
			TArray<FString> Notes;
			Taken += CSCityLotsLayoutTests_TakeSlack(Case, Held, Gpu, Notes);
			for (const FString& Note : Notes) AddInfo(Note);
		}
		return CSCityLotsLayoutTests_Compare(Case, Held, Gpu, Stats);
	};
	for (const FCSCityLotsLayoutTests_Case& Case : CSCityLotsLayoutTests_Cases())
	{
		const TArray<CSCity::FLot>* Cpu = Frozen.Find(Case.Name);
		if (!TestNotNull(FString::Printf(TEXT("%s: the CPU's plots"), *Case.Name), Cpu)) continue;
		const FCSCityLotsLayoutTests_Result Result = Run(Case, *Cpu);
		for (const FString& Note : Result.Notes) AddInfo(Note);
		TestTrue(FString::Printf(TEXT("%s: plots (%d)"), *Case.Name, Result.Cpu), Result.Cpu > 0);
		TestEqual(FString::Printf(TEXT("%s: as many plots"), *Case.Name), Result.Gpu, Result.Cpu);
		TestEqual(FString::Printf(TEXT("%s: plots only on the CPU"), *Case.Name), Result.OnlyCpu, 0);
		TestEqual(FString::Printf(TEXT("%s: plots only on the GPU"), *Case.Name), Result.OnlyGpu, 0);
		TestTrue(FString::Printf(TEXT("%s: at most one went either way on a threshold (%d)"), *Case.Name, Result.Flips), Result.Flips <= 1);
		TestEqual(FString::Printf(TEXT("%s: went either way on a reserved plot's threshold"), *Case.Name), Result.ReservedFlips, 0);
		TestTrue(FString::Printf(TEXT("%s: within half a centimetre (%.4f)"), *Case.Name, Result.Most), Result.Most <= 0.5);
		TestEqual(FString::Printf(TEXT("%s: left out at a limit"), *Case.Name), int32(Result.Stats.Dropped()), 0);
		TestEqual(FString::Printf(TEXT("%s: the GPU's count"), *Case.Name), int32(Result.Stats.Get(CSCity::ELotsLayoutStat::Plots)), Result.Gpu);
	}
	const FCSCityLotsLayoutTests_Case Random = CSCityLotsLayoutTests_Random();
	const TArray<CSCity::FLot>* RandomCpu = Frozen.Find(Random.Name);
	if (!TestNotNull(TEXT("random: the CPU's plots"), RandomCpu)) return false;
	const FCSCityLotsLayoutTests_Result Result = Run(Random, *RandomCpu);
	for (const FString& Note : Result.Notes) AddInfo(Note);
	AddInfo(FString::Printf(TEXT("random: %d plots on the CPU, %d on the GPU, %d only on the CPU, %d only on the GPU, %d either way on a threshold (within %.2f cm, %d on a reserved plot's), the rest at most %.4f cm apart"),
		Result.Cpu, Result.Gpu, Result.OnlyCpu, Result.OnlyGpu, Result.Flips, CSCityLotsLayoutTests_FlipBound, Result.ReservedFlips, Result.Most));
	TestTrue(FString::Printf(TEXT("random: plots (%d)"), Result.Cpu), Result.Cpu >= 200);
	TestTrue(TEXT("random: at most 0.5% on one side only"), double(Result.OnlyCpu + Result.OnlyGpu) <= 0.005 * Result.Cpu);
	TestTrue(FString::Printf(TEXT("random: at most 1%% either way on a threshold (%d)"), Result.Flips), double(Result.Flips) <= 0.01 * Result.Cpu);
	TestEqual(TEXT("random: went either way on a reserved plot's threshold"), Result.ReservedFlips, 0);
	TestTrue(FString::Printf(TEXT("random: within 2 cm (%.4f)"), Result.Most), Result.Most <= 2.0);
	TestEqual(TEXT("random: left out at a limit"), int32(Result.Stats.Dropped()), 0);
	if (bWrite)
	{
		const FString Path = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("CSCityTests"), TEXT("LotsLayoutCpuGolden.json"));
		const bool bSaved = FFileHelper::SaveStringToFile(CSCityLotsLayoutTests_GoldenJson(Golden), *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		TestTrue(FString::Printf(TEXT("the golden written to %s (%d cases, %d plots taken from the GPU)"), *Path, Golden.Num(), Taken), bSaved);
	}
	return true;
}

// CityEditGpu wave 12 D7 (the user's words of 2026-12-10: a complicated road reaches few of the plots near it; even with more shared memory,
// make the front stretches it takes fewer): a 16 m road (one slot a side, its building's 14 m from x 1 m to 15 m) with two roads of no
// setback and a metre's half width zigzagging 2 m deep across its +Y side's front band (its front at y 8 m), every point of them in it: one
// 1.6 m wide before the slot's first metres (160 legs, x 3.2 m to 4.8 m), one 18 m wide wholly before the slot (450 legs, x -19 m to -1 m).
// One stretch a point, as the list had it before, is past 1024 (the candidate then no plot, counted as Taken); now a point's stretch wholly
// off the slot is not listed, and a thread's that meet are one (each of the first road's meets every other's): 64 at the most. The plot
// keeps what is left: from the first road's clearance (its farthest point at x 4.8 m, a metre: 5.8 m) to the slot's end, 9.2 m. The first
// road's farthest point lies half a metre before the front (a point at a clearance's end limits no slant behind it).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsLayoutTakenRunsTest, "PCGPlugins.CSRoadNet.City.LotsLayoutTakenRuns",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsLayoutTakenRunsTest::RunTest(const FString& Parameters)
{
	FCSCityLotsLayoutTests_Case Case;
	Case.Name = TEXT("taken runs");
	Case.Settings.Seed = 7;
	CSCityLotsLayoutTests_Add(Case, CSCityLotsLayoutTests_Line(101, { FVector(0.0, 0.0, 0.0), FVector(1600.0, 0.0, 0.0) }));
	// Legs legs from x From, Step apart, between y 7.5 m and 9.5 m (its even points at 7.5 m).
	auto Zigzag = [](uint64 Id, double From, double Step, int32 Legs)
	{
		CSCity::FRoadLine Line;
		Line.Id = Id;
		Line.Group = Id;
		Line.HalfWidth = 100.0;
		Line.Setback = 0.0;
		Line.bZoned = false;
		for (int32 I = 0; I <= Legs; I++) Line.Points.Add(FVector(From + Step * I, I % 2 == 0 ? 750.0 : 950.0, 0.0));
		return Line;
	};
	Case.Roads.Add(Zigzag(102, 320.0, 1.0, 160));
	Case.Roads.Add(Zigzag(103, -1900.0, 4.0, 450));

	// The points the fit samples (CSCityLotsLayout_Roads' steps, the last leg's last point too) within the +Y side's front band (MinFill
	// deep, a point's clearance either way), as the list had them before; and of those the ones whose stretch reaches the slot.
	const CSCity::FRoadLine& Anchor = Case.Anchors[0];
	const double Inner = Anchor.HalfWidth + Anchor.Setback;
	const double MinFill = FMath::Max(200.0, Case.Settings.MinDepth * 0.5);
	const double SlotHalf = (Anchor.Points.Last().X - Anchor.Points[0].X - Case.Settings.Gap) * 0.5;
	const double Middle = (Anchor.Points.Last().X + Anchor.Points[0].X) * 0.5;
	int32 InBand = 0;
	int32 OnSlot = 0;
	for (const CSCity::FRoadLine& Road : Case.Roads)
	{
		const double Radius = Road.HalfWidth + (Road.Setback >= 0.0 ? Road.Setback : Case.Settings.Setback) * 0.5;
		for (int32 I = 0; I + 1 < Road.Points.Num(); I++)
		{
			const FVector2D A(Road.Points[I]);
			const FVector2D B(Road.Points[I + 1]);
			const int32 Steps = FMath::Max(1, FMath::CeilToInt32(FVector2D::Distance(A, B) / 100.0));
			const int32 Count = FMath::Min(Steps + (I + 2 == Road.Points.Num() ? 1 : 0), 64);
			for (int32 K = 0; K < Count; K++)
			{
				const FVector2D P = FMath::Lerp(A, B, double(K) / Steps);
				const double PT = P.Y - Inner;
				if (PT + Radius <= 0.0 || PT - Radius >= MinFill) continue;
				InBand++;
				const double PS = P.X - Middle;
				if (PS + Radius > -SlotHalf && PS - Radius < SlotHalf) OnSlot++;
			}
		}
	}
	AddInfo(FString::Printf(TEXT("%d points in the front band, %d of them reaching the slot"), InBand, OnSlot));
	TestEqual(TEXT("the points in the front band"), InBand, 481 + 1351);
	TestEqual(TEXT("the points reaching the slot"), OnSlot, 481);
	TestTrue(TEXT("one stretch a point is past the list's 1024"), InBand > 1024);

	CSCity::FLotsLayoutStats Stats;
	const TArray<CSCity::FLot> Lots = CSCityLotsLayoutTests_Gpu(Case, Stats);
	const uint32 MostTaken = Stats.Get(CSCity::ELotsLayoutStat::MostTaken);
	AddInfo(FString::Printf(TEXT("%d plots, the most front stretches a candidate listed %u"), Lots.Num(), MostTaken));
	TestEqual(TEXT("candidates left out with too many front stretches"), int32(Stats.Get(CSCity::ELotsLayoutStat::Taken)), 0);
	TestEqual(TEXT("left out at a limit"), int32(Stats.Dropped()), 0);
	TestTrue(FString::Printf(TEXT("the most front stretches a candidate listed (%u): one a thread at the most"), MostTaken), MostTaken >= 1u && MostTaken <= 64u);
	TestEqual(TEXT("plots"), Lots.Num(), 2);
	// The +Y side's: what the first road leaves of the slot; the other side's the slot.
	const double Free = 480.0 + 100.0;
	for (const CSCity::FLot& Lot : Lots)
	{
		double Low = TNumericLimits<double>::Max();
		double High = -TNumericLimits<double>::Max();
		for (const FVector2D& Corner : Lot.Corners)
		{
			Low = FMath::Min(Low, Corner.X);
			High = FMath::Max(High, Corner.X);
		}
		const bool bFree = Lot.Centre.Y > 0.0;
		const double WantLow = bFree ? Free : Middle - SlotHalf;
		const double WantHigh = Middle + SlotHalf;
		const TCHAR* What = bFree ? TEXT("+Y") : TEXT("-Y");
		AddInfo(FString::Printf(TEXT("%s side: x %.3f to %.3f, %.3f wide, %.3f deep"), What, Low, High, Lot.Width, Lot.Depth));
		TestTrue(FString::Printf(TEXT("%s side: from x %.3f (%.0f)"), What, Low, WantLow), FMath::Abs(Low - WantLow) <= 0.05);
		TestTrue(FString::Printf(TEXT("%s side: to x %.3f (%.0f)"), What, High, WantHigh), FMath::Abs(High - WantHigh) <= 0.05);
		TestTrue(FString::Printf(TEXT("%s side: %.3f wide (%.0f)"), What, Lot.Width, WantHigh - WantLow), FMath::Abs(Lot.Width - (WantHigh - WantLow)) <= 0.05);
		TestTrue(FString::Printf(TEXT("%s side: as deep as a filled plot keeps (%.1f)"), What, Lot.Depth), Lot.Depth >= MinFill);
	}
	return true;
}

#endif
