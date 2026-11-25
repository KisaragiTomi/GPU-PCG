// CityEditGpu wave 8 L8: the base laid out on the GPU (CSCityLotsLayoutGpu.h) against CSCity::LayoutLots on the same inputs, with the
// network's Place (CSRoadNetworkActor.cpp's) and LotVacant on both sides.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSCityLayout.h"
#include "CSCityLotsLayoutGpu.h"
#include "CSMeshWrite.h"
#include "CSRoadNetworkFile.h"
#include "Math/RandomStream.h"

namespace
{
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

// LayoutLots with the network's Place (ACSRoadNetworkActor::BuildBatchBuildings' lambda, word for word), less LotVacant's; by id.
TArray<CSCity::FLot> CSCityLotsLayoutTests_Cpu(const FCSCityLotsLayoutTests_Case& Case)
{
	const CSRoad::FSavedTerrain* Terrain = Case.Terrain.IsValid() && Case.Terrain->IsValid() ? Case.Terrain.Get() : nullptr;
	const FTransform& NetworkToWorld = Case.NetworkToWorld;
	const bool bPlinth = Case.bPlinth;
	auto GroundAt = [&NetworkToWorld, Terrain](const FVector2D& World)
	{
		const FVector Local = NetworkToWorld.InverseTransformPosition(FVector(World, 0.0));
		const FVector3d Unity = FVector3d(Local.X, Local.Z, -Local.Y) / 100.0;
		const double Height = Terrain->Sample(CSRoad::float3(static_cast<float>(Unity.X), 0.0f, static_cast<float>(Unity.Z)));
		return NetworkToWorld.TransformPosition(FVector(Unity.X, -Unity.Z, Height) * 100.0).Z;
	};
	auto Place = [Terrain, &GroundAt, bPlinth](CSCity::FLot& Lot)
	{
		double Lowest = TNumericLimits<double>::Max();
		if (Terrain)
		{
			double Highest = TNumericLimits<double>::Lowest();
			for (const FVector2D& Corner : Lot.Corners)
			{
				const double Ground = GroundAt(Corner);
				Lowest = FMath::Min(Lowest, Ground);
				Highest = FMath::Max(Highest, Ground);
			}
			if (Lot.Base - Highest > 300.0 || Lowest - Lot.Base > 300.0) return false;
		}
		if (bPlinth)
		{
			const double Top = FMath::Max(Lot.FrontHeightStart, Lot.FrontHeightEnd);
			const CSCity::FLot& Seated = Lot;
			if (Terrain) CSCity::SeatLot(Lot, Top, GroundAt);
			else CSCity::SeatLot(Lot, Top, [&Seated](const FVector2D& Point) { return CSCity::LotRoadHeight(Seated, Point); });
			return true;
		}
		Lot.Base = Terrain ? Lowest - 50.0 : Lot.Base - 50.0;
		return true;
	};
	TArray<CSCity::FLot> Laid = CSCity::LayoutLots(Case.Anchors, Case.Roads, Case.Reserved, Case.Settings, Place);
	Laid.RemoveAll([&Case](const CSCity::FLot& Lot) { return CSCity::LotVacant(Lot, Case.Settings.Seed, Case.Vacancy); });
	Laid.Sort([](const CSCity::FLot& A, const CSCity::FLot& B) { return A.Id < B.Id; });
	return Laid;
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

// A pair the two sides cut short differently on a threshold: with bFill, the same front (two corners each within half a centimetre of the
// other's, as wide), and the deeper of the two on the CPU's doubles (the CPU's plot, its back corners moved back to the GPU's depth when that
// is deeper) within CSCityLotsLayoutTests_FlipBound of a threshold Shrink or the give-way tests: a reserved plot half a Gap away (LayoutLots'
// ReservedGap, as Apart measures it), a road point at its clearance (half its setback from its edge), another plot a Gap less a centimetre
// away (RivalGap). The GPU's floats place a plot's sides here to about 0.01 cm, so a shape that near its threshold can go either way: the
// side that took it kept the deeper plot, the other cut it short. Anything else is a real difference. What decided it and its margin (the
// deeper shape's distance less the threshold, signed) into Why.
constexpr double CSCityLotsLayoutTests_FlipBound = 0.05;

bool CSCityLotsLayoutTests_Flip(const FCSCityLotsLayoutTests_Case& Case, const TArray<CSCity::FLot>& CpuLots, const CSCity::FLot& Cpu, const CSCity::FLot& Gpu, FString& Why)
{
	if (!Case.Settings.bFill || Cpu.Corners.Num() != 4 || Gpu.Corners.Num() != 4 || FMath::Abs(Cpu.Width - Gpu.Width) > 0.5) return false;
	int32 Shared = 0;
	for (const FVector2D& Corner : Cpu.Corners)
	{
		for (const FVector2D& Other : Gpu.Corners)
		{
			if (FVector2D::Distance(Corner, Other) > 0.5) continue;
			Shared++;
			break;
		}
	}
	if (Shared < 2) return false;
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
	auto Consider = [&Margin, &Why](double Signed, const FString& What)
	{
		if (FMath::Abs(Signed) >= FMath::Abs(Margin)) return;
		Margin = Signed;
		Why = What;
	};
	const double ReservedGap = Case.Settings.Gap * 0.5;
	const double RivalGap = FMath::Max(Case.Settings.Gap - 1.0, 0.0);
	for (int32 R = 0; R < Case.Reserved.Num(); R++) if (Case.Reserved[R].Num() >= 3) Consider(CSCityLotsLayoutTests_ApartDistance(Case.Reserved[R], Deeper) - ReservedGap, FString::Printf(TEXT("reserved plot %d, half a Gap"), R));
	for (const CSCity::FRoadLine& Road : Case.Roads)
	{
		const double Reach = Road.HalfWidth + (Road.Setback >= 0.0 ? Road.Setback : Case.Settings.Setback) * 0.5;
		for (int32 I = 0; I + 1 < Road.Points.Num(); I++)
		{
			// LayoutLots' points along the segment (a metre or less apart), both its ends.
			const FVector2D A(Road.Points[I]);
			const FVector2D B(Road.Points[I + 1]);
			const int32 Steps = FMath::Max(1, FMath::CeilToInt32(FVector2D::Distance(A, B) / 100.0));
			for (int32 K = 0; K <= Steps; K++) Consider(CSCityLotsLayoutTests_PointDistance(Deeper, FMath::Lerp(A, B, double(K) / Steps)) - Reach, FString::Printf(TEXT("road %llu's clearance"), Road.Id));
		}
	}
	for (const CSCity::FLot& Rival : CpuLots) if (Rival.Id != Cpu.Id) Consider(CSCityLotsLayoutTests_ApartDistance(Rival.Corners, Deeper) - RivalGap, FString::Printf(TEXT("plot %llx, a Gap less a centimetre"), Rival.Id));
	Why = FString::Printf(TEXT("%s, margin %+.3g cm"), *Why, Margin);
	return FMath::Abs(Margin) <= CSCityLotsLayoutTests_FlipBound;
}

// What a comparison found: plots only one side has, the pairs that went either way on a threshold (CSCityLotsLayoutTests_Flip), the most any
// other pair matched lies apart, the GPU's counts.
struct FCSCityLotsLayoutTests_Result
{
	int32 Cpu = 0;
	int32 Gpu = 0;
	int32 OnlyCpu = 0;
	int32 OnlyGpu = 0;
	int32 Flips = 0;
	double Most = 0.0;
	CSCity::FLotsLayoutStats Stats;
	TArray<FString> Notes;
};

FCSCityLotsLayoutTests_Result CSCityLotsLayoutTests_Compare(const FCSCityLotsLayoutTests_Case& Case)
{
	FCSCityLotsLayoutTests_Result Result;
	const TArray<CSCity::FLot> Cpu = CSCityLotsLayoutTests_Cpu(Case);
	const TArray<CSCity::FLot> Gpu = CSCityLotsLayoutTests_Gpu(Case, Result.Stats);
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
		if (Gap > 0.5 && CSCityLotsLayoutTests_Flip(Case, Cpu, Lot, *Other, Why))
		{
			// Every flip logged, past the notes' room too.
			Result.Flips++;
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

// Each small case: the same plots by id on both sides, each within half a centimetre but at most one that went either way on a threshold
// (CSCityLotsLayoutTests_Flip, logged); none left out at a limit. The random network: at most 0.5% of the plots on one side only and 1% that
// went either way on a threshold, the rest within 2 cm (every difference logged). 11-24: the random network's two plots that differed (one
// deeper on each side) were both a reserved plot's corner exactly half a Gap from the plot's side (Fit's stretch taken ends there): LayoutLots'
// doubles 100 +2.8e-13 and 100 -2.7e-13 cm, the GPU's floats the other way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSCityLotsLayoutGpuParityTest, "PCGPlugins.CSRoadNet.City.LotsLayoutGpuParity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSCityLotsLayoutGpuParityTest::RunTest(const FString& Parameters)
{
	for (const FCSCityLotsLayoutTests_Case& Case : CSCityLotsLayoutTests_Cases())
	{
		const FCSCityLotsLayoutTests_Result Result = CSCityLotsLayoutTests_Compare(Case);
		for (const FString& Note : Result.Notes) AddInfo(Note);
		TestTrue(FString::Printf(TEXT("%s: plots (%d)"), *Case.Name, Result.Cpu), Result.Cpu > 0);
		TestEqual(FString::Printf(TEXT("%s: as many plots"), *Case.Name), Result.Gpu, Result.Cpu);
		TestEqual(FString::Printf(TEXT("%s: plots only on the CPU"), *Case.Name), Result.OnlyCpu, 0);
		TestEqual(FString::Printf(TEXT("%s: plots only on the GPU"), *Case.Name), Result.OnlyGpu, 0);
		TestTrue(FString::Printf(TEXT("%s: at most one went either way on a threshold (%d)"), *Case.Name, Result.Flips), Result.Flips <= 1);
		TestTrue(FString::Printf(TEXT("%s: within half a centimetre (%.4f)"), *Case.Name, Result.Most), Result.Most <= 0.5);
		TestEqual(FString::Printf(TEXT("%s: left out at a limit"), *Case.Name), int32(Result.Stats.Dropped()), 0);
		TestEqual(FString::Printf(TEXT("%s: the GPU's count"), *Case.Name), int32(Result.Stats.Get(CSCity::ELotsLayoutStat::Plots)), Result.Gpu);
	}
	const FCSCityLotsLayoutTests_Case Random = CSCityLotsLayoutTests_Random();
	const FCSCityLotsLayoutTests_Result Result = CSCityLotsLayoutTests_Compare(Random);
	for (const FString& Note : Result.Notes) AddInfo(Note);
	AddInfo(FString::Printf(TEXT("random: %d plots on the CPU, %d on the GPU, %d only on the CPU, %d only on the GPU, %d either way on a threshold (within %.2f cm), the rest at most %.4f cm apart"),
		Result.Cpu, Result.Gpu, Result.OnlyCpu, Result.OnlyGpu, Result.Flips, CSCityLotsLayoutTests_FlipBound, Result.Most));
	TestTrue(FString::Printf(TEXT("random: plots (%d)"), Result.Cpu), Result.Cpu >= 200);
	TestTrue(TEXT("random: at most 0.5% on one side only"), double(Result.OnlyCpu + Result.OnlyGpu) <= 0.005 * Result.Cpu);
	TestTrue(FString::Printf(TEXT("random: at most 1%% either way on a threshold (%d)"), Result.Flips), double(Result.Flips) <= 0.01 * Result.Cpu);
	TestTrue(FString::Printf(TEXT("random: within 2 cm (%.4f)"), Result.Most), Result.Most <= 2.0);
	TestEqual(TEXT("random: left out at a limit"), int32(Result.Stats.Dropped()), 0);
	return true;
}

#endif
