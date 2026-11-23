#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Async/TaskGraphInterfaces.h"
#include "CSMesh.h"
#include "CSMeshWrite.h"
#include "CSRoadDecalInstances.h"
#include "CSRoadGpuDecals.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadSplineActor.h"
#include "CSRoadTestUtils.h"
#include "Engine/World.h"
#include "RenderingThread.h"
#include "Tests/AutomationEditorCommon.h"

using namespace CSRoad;

namespace
{
// The CPU's assembly of the decal instances before CityEditGpu B3 (CSRoadDecalInstances.cpp's BuildDecalInstances, as it stood): the
// reference the GPU's instances are held to. The items (the network's space, Unity metres) as instances in world space; batches by
// material slot, priority and columns in order of first appearance, instances in item order. The projected and clipped items take their
// heights from FitHeights; without, they are left out.
struct FCSRoadDecalGpuTests_Batch
{
	int32 MaterialSlot = 0;
	int32 Priority = 0;
	bool bFitted = false;
	int32 Columns = 1;
	int32 Floats = DecalData::Count;
	TArray<FTransform> Transforms;
	TArray<float> Data;
	// Per instance: the item it is of.
	TArray<int32> Items;
};

FVector CSRoadDecalGpuTests_Point(const FVector (&P)[4], double T)
{
	const double S = 1.0 - T;
	return P[0] * (S * S * S) + P[1] * (3.0 * S * S * T) + P[2] * (3.0 * S * T * T) + P[3] * (T * T * T);
}

FVector CSRoadDecalGpuTests_Derivative(const FVector (&P)[4], double T)
{
	const double S = 1.0 - T;
	return ((P[1] - P[0]) * (S * S) + (P[2] - P[1]) * (2.0 * S * T) + (P[3] - P[2]) * (T * T)) * 3.0;
}

double CSRoadDecalGpuTests_CurveY(const Bezier4x3& Curve, bool bStraight, double T)
{
	const double S = 1.0 - T;
	if (bStraight) return FMath::Lerp(double(Curve.a.y), double(Curve.d.y), T);
	return Curve.a.y * (S * S * S) + Curve.b.y * (3.0 * S * S * T) + Curve.c.y * (3.0 * S * T * T) + Curve.d.y * (T * T * T);
}

void CSRoadDecalGpuTests_Reference(const FGpuDecalInput& Decals, const FTransform& NetworkToWorld, TArray<FCSRoadDecalGpuTests_Batch>& Out, const TArray<float>* FitHeights)
{
	Out.Reset();
	TMap<FIntVector, int32> BatchOf;
	const double Scale = NetworkToWorld.GetScale3D().GetAbsMax();
	constexpr int32 Stride = DecalFitColumns + 1;
	for (int32 ItemIndex = 0; ItemIndex < Decals.Items.Num(); ItemIndex++)
	{
		const FGpuDecalItem& Item = Decals.Items[ItemIndex];
		const bool bStraight = Item.Kind == uint32(EDecalKind::Clipped);
		const bool bFitted = Item.Kind != uint32(EDecalKind::Strip);
		const int32 Rows = FMath::Max(int32(Item.Rows), 1);
		if (bFitted && (!FitHeights || int64(Item.VertexOffset) + int64(Rows + 1) * Stride > int64(FitHeights->Num()))) continue;
		FVector P[4] = { NetworkToWorld.TransformPosition(DecalToUnreal(Item.Curve.a)), NetworkToWorld.TransformPosition(DecalToUnreal(Item.Curve.b)),
			NetworkToWorld.TransformPosition(DecalToUnreal(Item.Curve.c)), NetworkToWorld.TransformPosition(DecalToUnreal(Item.Curve.d)) };
		if (bStraight)
		{
			P[1] = FMath::Lerp(P[0], P[3], 1.0 / 3.0);
			P[2] = FMath::Lerp(P[0], P[3], 2.0 / 3.0);
		}
		const double Width = double(Item.Width) * 100.0 * Scale;
		const double Lift = double(Item.Lift) * 100.0 * Scale;
		const double HeightScale = 100.0 * NetworkToWorld.GetScale3D().Z;
		auto Surface = [&](int32 GridRow, int32 Column) { return (*FitHeights)[int32(Item.VertexOffset) + GridRow * Stride + Column]; };
		int32 Columns = DecalFitColumns;
		if (bFitted)
		{
			bool bAllOn = true;
			for (int32 GridRow = 0; GridRow <= Rows && bAllOn; GridRow++) for (int32 Column = 0; Column < Stride; Column++) bAllOn &= !FMath::IsNaN(Surface(GridRow, Column));
			for (const int32 Choice : DecalFitColumnChoices)
			{
				if (!bAllOn || Choice >= DecalFitColumns) break;
				const int32 Step = DecalFitColumns / Choice;
				bool bFits = true;
				for (int32 GridRow = 0; GridRow <= Rows && bFits; GridRow++)
				{
					for (int32 Column = 0; Column < Stride; Column++)
					{
						const int32 Low = FMath::Min(Column / Step * Step, DecalFitColumns - Step);
						const double Between = FMath::Lerp(double(Surface(GridRow, Low)), double(Surface(GridRow, Low + Step)), double(Column - Low) / Step);
						bFits &= FMath::Abs(Between - double(Surface(GridRow, Column))) * HeightScale <= DecalFitTolerance;
					}
				}
				if (!bFits) continue;
				Columns = Choice;
				break;
			}
		}
		const int32 Priority = DecalPriority(Item);
		int32& Batch = BatchOf.FindOrAdd(FIntVector(int32(Item.MaterialSlot), Priority, bFitted ? Columns : 0), INDEX_NONE);
		if (Batch == INDEX_NONE)
		{
			Batch = Out.Num();
			FCSRoadDecalGpuTests_Batch& Added = Out.AddDefaulted_GetRef();
			Added.MaterialSlot = int32(Item.MaterialSlot);
			Added.Priority = Priority;
			Added.bFitted = bFitted;
			Added.Columns = bFitted ? Columns : 1;
			Added.Floats = bFitted ? DecalData::FittedCount(Columns) : DecalData::Count;
		}
		FCSRoadDecalGpuTests_Batch& Into = Out[Batch];
		const float4 Distance = bStraight ? float4(0.0f, Item.Distance.w / 3.0f, Item.Distance.w * 2.0f / 3.0f, Item.Distance.w) : Item.Distance;
		const float Height = Item.UVArea.w - Item.UVArea.y;
		const int32 Pieces = FMath::DivideAndRoundUp(Rows, DecalStripRows);
		for (int32 Piece = 0; Piece < Pieces; Piece++)
		{
			const double T0 = bFitted ? double(Piece * DecalStripRows) / Rows : double(Piece) / Pieces;
			const double T1 = bFitted ? double((Piece + 1) * DecalStripRows) / Rows : double(Piece + 1) / Pieces;
			const double TEnd = FMath::Min(T1, 1.0);
			const double Span = (TEnd - T0) / 3.0;
			const FVector Start = CSRoadDecalGpuTests_Point(P, T0);
			const FVector End = CSRoadDecalGpuTests_Point(P, TEnd);
			FBox Box(ForceInit);
			for (const FVector& Point : { Start, Start + CSRoadDecalGpuTests_Derivative(P, T0) * Span, End - CSRoadDecalGpuTests_Derivative(P, TEnd) * Span, End }) Box += Point;
			Box = Box.ExpandBy(Width * 0.5 + Lift + 1.0);
			int32 Quantized[(DecalStripRows + 1) * Stride + 1];
			const int32 Points = (DecalStripRows + 1) * (Columns + 1);
			if (bFitted)
			{
				for (int32 Row = 0; Row <= DecalStripRows; Row++)
				{
					const int32 GridRow = FMath::Min(Piece * DecalStripRows + Row, Rows);
					const double T = double(GridRow) / Rows;
					const double CurveY = CSRoadDecalGpuTests_CurveY(Item.Curve, bStraight, T);
					const FVector CurvePoint = CSRoadDecalGpuTests_Point(P, T);
					for (int32 Column = 0; Column <= Columns; Column++)
					{
						const float Landed = Surface(GridRow, Column * (DecalFitColumns / Columns));
						int32& Q = Quantized[Row * (Columns + 1) + Column];
						if (FMath::IsNaN(Landed))
						{
							Q = DecalData::FitHeightOff;
							continue;
						}
						const double Above = (double(Landed) - CurveY) * HeightScale;
						Q = FMath::Clamp(int32(FMath::RoundToDouble(Above * 10.0)) + DecalData::FitHeightZero, 0, DecalData::FitHeightOff - 1);
						Box += FVector(CurvePoint.X, CurvePoint.Y, CurvePoint.Z + Above - 1.0);
						Box += FVector(CurvePoint.X, CurvePoint.Y, CurvePoint.Z + Above + Lift + 1.0);
					}
				}
				Quantized[Points] = DecalData::FitHeightOff;
			}
			const FVector Origin = Box.Min;
			const FVector Size = Box.GetSize();
			Into.Transforms.Add(FTransform(FQuat::Identity, Origin, Size));
			Into.Items.Add(ItemIndex);
			float* Data = &Into.Data[Into.Data.AddZeroed(Into.Floats)];
			if (bFitted)
			{
				Data[DecalData::Columns] = float(Columns);
				for (int32 K = 0; K * 2 < Points; K++) Data[DecalData::Heights + K] = float(Quantized[K * 2] + Quantized[K * 2 + 1] * 4096);
			}
			auto Put = [Data](int32 At, const FVector& V)
			{
				Data[At + 0] = float(V.X);
				Data[At + 1] = float(V.Y);
				Data[At + 2] = float(V.Z);
			};
			Put(DecalData::A, P[0] - Origin);
			Put(DecalData::B, P[1] - Origin);
			Put(DecalData::C, P[2] - Origin);
			Put(DecalData::D, P[3] - Origin);
			Put(DecalData::Scale, Size);
			Data[DecalData::T0] = float(T0);
			Data[DecalData::T1] = float(T1);
			Data[DecalData::Width] = float(Width);
			Data[DecalData::Lift] = float(Lift);
			Data[DecalData::Straight] = bStraight ? 1.0f : 0.0f;
			Data[DecalData::UMin] = Item.UVArea.x;
			Data[DecalData::UMax] = Item.UVArea.z;
			Data[DecalData::VMin] = Item.UVArea.y;
			Data[DecalData::VCurve + 0] = Distance.x * Height;
			Data[DecalData::VCurve + 1] = Distance.y * Height;
			Data[DecalData::VCurve + 2] = Distance.z * Height;
			Data[DecalData::VCurve + 3] = Distance.w * Height;
			Data[DecalData::Length] = Item.Length;
			Data[DecalData::Weights + 0] = Item.Weights.x;
			Data[DecalData::Weights + 1] = Item.Weights.y;
			Data[DecalData::Connected + 0] = Item.Connected.x;
			Data[DecalData::Connected + 1] = Item.Connected.y;
			Data[DecalData::Smoothing] = Item.Smoothing;
		}
	}
}

// Where two pieces' floats differ most, by kind of float: positions and the scale (cm), the stretch, the rest; and heights (millimetre
// steps).
struct FCSRoadDecalGpuTests_Worst
{
	double Origin = 0.0;
	double Size = 0.0;
	double Offsets = 0.0;
	double Stretch = 0.0;
	double Rest = 0.0;
	int32 HeightSteps = 0;
	int32 HalfMillimetres = 0;
	FString Where;
};
}

// CityEditGpu B3: the decal instances the GPU writes (CSRoadDecal.usf DecalColumnsCS, DecalWriteCS) equal what the CPU's assembly made of
// the same items and heights before (CSRoadDecalGpuTests_Reference, as BuildDecalInstances stood), on golden scenarios with junction
// connectors, crosswalks and lane markings, the network turned 15 degrees and 400 m from the origin: the same instances per item, the same
// columns for each fitted grid, the origin and size within 0.01 cm (float against double, 400 m out), the offsets the material reads within
// 0.005 cm, the stretch exactly but for the last float bit, the rest (UV, fades, widths, the columns) within 1e-4, and every height to the
// millimetre (a step more only where the height sits on a half millimetre). The look then is the same: the materials read nothing else. And
// the round's fit (receivers kept as corners, no road mesh bound: the network actor's tiles) lands every point as the road mesh's own fit
// does, to the bit: on or off the surface alike (a point on a receiver's edge too), so that a tile's grids take the columns a whole build's
// take (CSRoadDecalInstances.h, Same bits).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadDecalGpuInstancesTest, "PCGPlugins.CSRoadNet.Decals.GpuInstances",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadDecalGpuInstancesTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	const TArray<FString> Ids = CSRoadTest::GoldenScenarioIds();
	if (Ids.Num() == 0)
	{
		AddWarning(TEXT("No golden data in Data/CS2Road/Golden (skipped)"));
		return true;
	}
	const FTransform NetworkToWorld(FRotator(0.0, 15.0, 0.0), FVector(40000.0, -20000.0, 120.0));
	constexpr int32 MaxScenarios = 6;
	int32 Scenarios = 0;
	int32 Items = 0;
	int32 FittedItems = 0;
	int32 Pieces = 0;
	int32 CountMismatches = 0;
	int32 ColumnFlips = 0;
	int32 WrongSteps = 0;
	int64 FitPoints = 0;
	int64 RoundOnOff = 0;
	int64 RoundOtherBits = 0;
	double WorstRound = 0.0;
	FCSRoadDecalGpuTests_Worst Worst;
	bool bStrips = false;
	bool bProjected = false;
	bool bClipped = false;
	for (const FString& Id : Ids)
	{
		if (Scenarios >= MaxScenarios) break;
		TSharedPtr<FJsonObject> Golden;
		TArray64<uint8> Bin;
		if (!CSRoadTest::LoadGolden(Id, Golden, Bin)) continue;
		FGraph Graph;
		Graph.bLeftHandTraffic = Golden->GetBoolField(TEXT("leftHand"));
		FString Error;
		FGpuGeometryInput Geometry;
		FGpuGeometryResult GeometryResult;
		FGpuRoadMeshInput Mesh;
		FGpuDecalInput Decals;
		if (!Graph.Build(Lib.Assets, CSRoadTest::ScenarioSpecs(Golden), TArray<FSavedNode>(), Error) || !Geometry.Build(Graph, Lib.Assets, nullptr, Error)
			|| !Mesh.Build(Graph, Lib.Assets, Error) || !RunRefineCountsBlocking(Geometry, Mesh, Error) || !CSRoadTest::GoldenGeometry(Golden, Graph, GeometryResult)
			|| !Decals.Build(Graph, Lib.Assets, GeometryResult, Mesh, Error))
		{
			AddError(FString::Printf(TEXT("%s: %s"), *Id, *Error));
			continue;
		}
		// Junctions and markings: a scenario with fitted grids.
		if (Decals.NumFitHeights == 0) continue;
		Scenarios++;
		TArray<FDecalItemInstances> Gpu;
		TArray<float> Heights;
		if (!RunDecalInstancesBlocking(Geometry, Mesh, Decals, NetworkToWorld, Gpu, Error, &Heights))
		{
			AddError(FString::Printf(TEXT("%s: %s"), *Id, *Error));
			continue;
		}
		// The round's way (the receivers kept as corners, fitted in a graph without the road mesh: the network actor's tiles) lands every
		// point where the road mesh's own fit does.
		TArray<float> RoundHeights;
		if (!RunDecalFitBlocking(Geometry, Mesh, Decals, RoundHeights, Error, nullptr, true) || RoundHeights.Num() != Heights.Num())
		{
			AddError(FString::Printf(TEXT("%s: the round's fit: %s"), *Id, *Error));
			continue;
		}
		for (int32 Point = 0; Point < Heights.Num(); Point++)
		{
			FitPoints++;
			const bool bOn = !FMath::IsNaN(Heights[Point]);
			if (bOn != !FMath::IsNaN(RoundHeights[Point])) RoundOnOff++;
			else if (bOn && FMath::AsUInt(Heights[Point]) != FMath::AsUInt(RoundHeights[Point]))
			{
				RoundOtherBits++;
				WorstRound = FMath::Max(WorstRound, double(FMath::Abs(Heights[Point] - RoundHeights[Point])));
			}
		}
		TArray<FCSRoadDecalGpuTests_Batch> Reference;
		CSRoadDecalGpuTests_Reference(Decals, NetworkToWorld, Reference, &Heights);
		// The reference's pieces by item, in order.
		TArray<TArray<TPair<int32, int32>>> ReferenceOf;
		ReferenceOf.SetNum(Decals.Items.Num());
		for (int32 Batch = 0; Batch < Reference.Num(); Batch++) for (int32 Instance = 0; Instance < Reference[Batch].Items.Num(); Instance++) ReferenceOf[Reference[Batch].Items[Instance]].Add({ Batch, Instance });
		for (int32 ItemIndex = 0; ItemIndex < Decals.Items.Num(); ItemIndex++)
		{
			const FGpuDecalItem& Item = Decals.Items[ItemIndex];
			const FDecalItemInstances& Mine = Gpu[ItemIndex];
			const TArray<TPair<int32, int32>>& Theirs = ReferenceOf[ItemIndex];
			Items++;
			bStrips |= Item.Kind == uint32(EDecalKind::Strip);
			bProjected |= Item.Kind == uint32(EDecalKind::Projected);
			bClipped |= Item.Kind == uint32(EDecalKind::Clipped);
			const bool bFitted = Item.Kind != uint32(EDecalKind::Strip);
			FittedItems += bFitted ? 1 : 0;
			if (Mine.Origins.Num() != Theirs.Num())
			{
				CountMismatches++;
				AddInfo(FString::Printf(TEXT("%s item %d: %d instances, the CPU made %d"), *Id, ItemIndex, Mine.Origins.Num(), Theirs.Num()));
				continue;
			}
			if (Theirs.Num() == 0) continue;
			const FCSRoadDecalGpuTests_Batch& Batch = Reference[Theirs[0].Key];
			if (bFitted && Mine.Columns != Batch.Columns)
			{
				// A run between points within float of DecalFitTolerance: either is right; nothing else to compare.
				ColumnFlips++;
				AddInfo(FString::Printf(TEXT("%s item %d: drawn with %d columns, the CPU picked %d"), *Id, ItemIndex, Mine.Columns, Batch.Columns));
				continue;
			}
			if (!bFitted && Mine.Columns != 0) CountMismatches++;
			for (int32 Piece = 0; Piece < Theirs.Num(); Piece++)
			{
				Pieces++;
				const FTransform& Transform = Batch.Transforms[Theirs[Piece].Value];
				const float* Expected = Batch.Data.GetData() + Theirs[Piece].Value * Batch.Floats;
				const float* Got = Mine.Data.GetData() + Piece * Mine.Floats;
				const FString Where = FString::Printf(TEXT("%s item %d piece %d"), *Id, ItemIndex, Piece);
				auto Note = [&Worst, &Where](double& Into, double Off)
				{
					if (Off <= Into) return;
					Into = Off;
					Worst.Where = Where;
				};
				Note(Worst.Origin, (Mine.Origins[Piece] - Transform.GetLocation()).GetAbsMax());
				Note(Worst.Size, (Mine.Sizes[Piece] - Transform.GetScale3D()).GetAbsMax());
				if (Mine.Floats != Batch.Floats)
				{
					CountMismatches++;
					continue;
				}
				for (int32 Float = 0; Float < DecalData::Heights && Float < Batch.Floats; Float++)
				{
					const double Off = FMath::Abs(double(Got[Float]) - double(Expected[Float]));
					if (Float < DecalData::T0) Note(Worst.Offsets, Off);
					else if (Float <= DecalData::T1) Note(Worst.Stretch, Off);
					else Note(Worst.Rest, Off / FMath::Max(1.0, FMath::Abs(double(Expected[Float]))));
				}
				// The heights, a pair a float: each within a millimetre step of the CPU's.
				for (int32 Float = DecalData::Heights; Float < Batch.Floats; Float++)
				{
					const uint32 A = uint32(Got[Float]);
					const uint32 B = uint32(Expected[Float]);
					for (const uint32 Shift : { 0u, 12u })
					{
						const int32 QA = int32((A >> Shift) & 4095u);
						const int32 QB = int32((B >> Shift) & 4095u);
						const int32 Steps = FMath::Abs(QA - QB);
						if ((QA == DecalData::FitHeightOff) != (QB == DecalData::FitHeightOff) || Steps > 1)
						{
							WrongSteps++;
							if (WrongSteps <= 5) AddInfo(FString::Printf(TEXT("%s: a height %d against the CPU's %d (float %d)"), *Where, QA, QB, Float));
						}
						else if (Steps == 1) Worst.HalfMillimetres++;
						Worst.HeightSteps = FMath::Max(Worst.HeightSteps, Steps);
					}
				}
			}
		}
	}
	if (Scenarios == 0)
	{
		AddWarning(TEXT("No golden scenario has fitted decals (skipped)"));
		return true;
	}
	AddInfo(FString::Printf(TEXT("%d scenarios: %d items (%d fitted), %d pieces compared; worst: origin %.5f cm, size %.5f cm, offsets %.5f cm, stretch %.2e, the rest %.2e (relative), %d heights a half millimetre off (%s)"),
		Scenarios, Items, FittedItems, Pieces, Worst.Origin, Worst.Size, Worst.Offsets, Worst.Stretch, Worst.Rest, Worst.HalfMillimetres, *Worst.Where));
	TestTrue(TEXT("strips, connectors and crosswalks among the items"), bStrips && bProjected && bClipped);
	TestEqual(TEXT("items whose instances differ in number or layout from the CPU's"), CountMismatches, 0);
	TestTrue(FString::Printf(TEXT("fitted grids drawn with other columns than the CPU picked (%d of %d; at most 1%%, a run within float of the tolerance)"), ColumnFlips, FittedItems),
		ColumnFlips <= FMath::Max(1, FittedItems / 100));
	TestTrue(FString::Printf(TEXT("instance origins within 0.01 cm of the CPU's (%.5f at %s)"), Worst.Origin, *Worst.Where), Worst.Origin < 0.01);
	TestTrue(FString::Printf(TEXT("instance sizes within 0.01 cm of the CPU's (%.5f)"), Worst.Size), Worst.Size < 0.01);
	TestTrue(FString::Printf(TEXT("curve offsets and scale within 0.005 cm of the CPU's (%.5f)"), Worst.Offsets), Worst.Offsets < 0.005);
	TestTrue(FString::Printf(TEXT("the stretch as the CPU's (%.2e)"), Worst.Stretch), Worst.Stretch < 1e-6);
	TestTrue(FString::Printf(TEXT("UV, fades, width, lift and columns as the CPU's (%.2e relative)"), Worst.Rest), Worst.Rest < 1e-4);
	TestEqual(TEXT("heights more than a millimetre step from the CPU's, or on and off the surface otherwise"), WrongSteps, 0);
	AddInfo(FString::Printf(TEXT("the round's fit (corners): %lld points, %lld on and off the surface otherwise, %lld at other bits (worst %.2e m)"), FitPoints, RoundOnOff, RoundOtherBits, WorstRound));
	TestEqual(TEXT("points the round's fit lands on and off the surface otherwise than the road mesh's own fit (a point on a receiver's edge must land alike)"), RoundOnOff, int64(0));
	TestEqual(TEXT("points the round's fit lands at other bits than the road mesh's own fit"), RoundOtherBits, int64(0));
	return true;
}

namespace
{
ACSRoadSplineActor* CSRoadDecalGpuTests_Road(UWorld* World, ACSRoadNetworkActor* Network, const TArray<FVector>& Points, const FString& Prefab)
{
	ACSRoadSplineActor* Road = World->SpawnActor<ACSRoadSplineActor>();
	Road->AttachToActor(Network, FAttachmentTransformRules::KeepRelativeTransform);
	Road->Spline->Prefab = Prefab;
	Road->Spline->SetSplinePoints(Points, ESplineCoordinateSpace::Local);
	return Road;
}

// Each decal drawn as its material, priority, origin and size (0.1 mm) and floats, counted.
TMap<FString, int32> CSRoadDecalGpuTests_Drawn(ACSRoadNetworkActor* Network, int32& OutCount)
{
	TMap<FString, int32> Out;
	OutCount = 0;
	for (const ACSRoadNetworkActor::FDecalForTest& Decal : Network->DecalInstancesForTest())
	{
		FString Key = FString::Printf(TEXT("%s|%d|%lld,%lld,%lld|%lld,%lld,%lld|"), *Decal.Material, Decal.Priority, FMath::RoundToInt64(Decal.Origin.X * 10.0), FMath::RoundToInt64(Decal.Origin.Y * 10.0),
			FMath::RoundToInt64(Decal.Origin.Z * 10.0), FMath::RoundToInt64(Decal.Size.X * 10.0), FMath::RoundToInt64(Decal.Size.Y * 10.0), FMath::RoundToInt64(Decal.Size.Z * 10.0));
		for (const float Value : Decal.Data) Key += FString::Printf(TEXT("%.4f,"), Value);
		Out.FindOrAdd(Key)++;
		OutCount++;
	}
	return Out;
}
}

// CityEditGpu B3: a road dragged a few metres at a time with markings on, built in tiles without waiting: no tick waits for the render
// thread (UCSMesh::CountedBlockingFlush: a decal round is one graph enqueued after the road meshes', and the pool's pages have room, so no
// page and no component is made), the decals are drawn all along, and once the drag stops they are the decals a whole build draws.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCSRoadTilesDecalsNoWaitTest, "PCGPlugins.CSRoadNet.Tiles.DecalsNoWait",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

bool FCSRoadTilesDecalsNoWaitTest::RunTest(const FString& Parameters)
{
	CSRoadTest::FLibrary& Lib = CSRoadTest::Library();
	if (!Lib.bLoaded)
	{
		AddWarning(Lib.Error + TEXT(" (skipped)"));
		return true;
	}
	UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
	if (!TestNotNull(TEXT("editor world"), World)) return false;
	ACSRoadNetworkActor* Network = World->SpawnActor<ACSRoadNetworkActor>(FVector(40000.0, -20000.0, 0.0), FRotator(0.0, 15.0, 0.0));
	if (!TestNotNull(TEXT("network actor"), Network)) return false;
	Network->TileSize = 128.0f;
	Network->MaxTilesPerBatch = 0;
	Network->bLocalUpdate = true;
	Network->bBakeNanite = false;
	Network->bBuildMarkings = true;
	Network->bBatchBuildings = false;
	// Whatever else holds video memory on the machine.
	Network->MinFreeVideoMemory = 0;
	// Only the roads and their decals write: no cars.
	Network->SetShowTraffic(false);
	// Three streets east to west crossed by four north to south, one of them a medium road (cm).
	TArray<ACSRoadSplineActor*> Roads;
	for (const double Y : { -9000.0, 0.0, 9000.0 }) Roads.Add(CSRoadDecalGpuTests_Road(World, Network, { FVector(-21000.0, Y, 0.0), FVector(21000.0, Y, 0.0) }, TEXT("Small Road")));
	for (const double X : { -18000.0, -6000.0, 6000.0, 18000.0 }) Roads.Add(CSRoadDecalGpuTests_Road(World, Network, { FVector(X, -16000.0, 0.0), FVector(X, 0.0, 0.0), FVector(X + 1500.0, 16000.0, 0.0) }, X == 6000.0 ? TEXT("Medium Road") : TEXT("Small Road")));
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("built: error"), Network->LastError, FString());
	const int32 Components = Network->DecalComponentsForTest();
	const int32 Pages = Network->DecalPagesMadeForTest();
	TestTrue(FString::Printf(TEXT("built: decals drawn (%d instances by %d components)"), Network->NumMarkingInstances, Components), Network->NumMarkingInstances > 0 && Components > 0);
	TestEqual(TEXT("built: the decal components on the network, as many as the pool has"), Network->DecalComponents().Num(), Components);

	// Frames as the editor runs them until the drag step's tiles have landed: the network's tick (counted), then the render thread and the
	// game thread's tasks. Returns the ticks' waits.
	auto Drive = [&]()
	{
		int64 Waits = 0;
		for (int32 Frame = 0; Frame < 3000; Frame++)
		{
			const int64 Before = UCSMesh::GetBlockingFlushCount();
			Network->Tick(0.0f);
			Waits += UCSMesh::GetBlockingFlushCount() - Before;
			if (!Network->IsBuilding() && !Network->IsUpdatePending() && Network->PendingTiles == 0 && CSMeshWrite::MeshWritesInFlight() == 0) break;
			FlushRenderingCommands();
			if (!FTaskGraphInterface::Get().IsThreadProcessingTasks(ENamedThreads::GameThread)) FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FPlatformProcess::Sleep(0.002f);
		}
		// The tick after: the round of the last tiles written, if it has not run.
		const int64 Before = UCSMesh::GetBlockingFlushCount();
		Network->Tick(0.0f);
		Waits += UCSMesh::GetBlockingFlushCount() - Before;
		return Waits;
	};

	// The easternmost street's north end dragged west and back, four metres a step.
	ACSRoadSplineActor* East = Roads.Last();
	int32 Steps = 0;
	int64 Waits = 0;
	for (const double Offset : { -400.0, -800.0, -1200.0, -800.0, -400.0, 0.0, 400.0 })
	{
		East->Spline->SetLocationAtSplinePoint(2, FVector(18000.0 + 1500.0 + Offset, 16000.0, 0.0), ESplineCoordinateSpace::Local);
		const int64 Step = Drive();
		TestEqual(FString::Printf(TEXT("drag step %d: waits in the ticks"), Steps), Step, int64(0));
		TestEqual(FString::Printf(TEXT("drag step %d: error"), Steps), Network->LastError, FString());
		TestTrue(FString::Printf(TEXT("drag step %d: decals drawn"), Steps), Network->NumMarkingInstances > 0);
		Waits += Step;
		Steps++;
	}
	TestEqual(TEXT("dragged: decal pages made"), Network->DecalPagesMadeForTest(), Pages);
	TestEqual(TEXT("dragged: decal components"), Network->DecalComponentsForTest(), Components);
	AddInfo(FString::Printf(TEXT("%d drag steps, %lld waits; %d decal instances by %d components on %d pages"), Steps, Waits, Network->NumMarkingInstances, Components, Pages));

	// Once it stops: the decals a whole build draws.
	Network->FinishWrites();
	int32 Dragged = 0;
	const TMap<FString, int32> Tiled = CSRoadDecalGpuTests_Drawn(Network, Dragged);
	TestEqual(TEXT("dragged: the instances drawn are those counted"), Dragged, Network->NumMarkingInstances);
	Network->bLocalUpdate = false;
	Network->Rebuild();
	Network->FinishWrites();
	TestEqual(TEXT("whole: error"), Network->LastError, FString());
	int32 Whole = 0;
	const TMap<FString, int32> Built = CSRoadDecalGpuTests_Drawn(Network, Whole);
	TestTrue(TEXT("whole: decals drawn"), Whole > 0);
	TestEqual(TEXT("dragged in tiles against whole: decal instances"), Dragged, Whole);
	int32 Differences = 0;
	auto Count = [&](const TMap<FString, int32>& A, const TMap<FString, int32>& B, const TCHAR* Side)
	{
		for (const TPair<FString, int32>& Pair : A)
		{
			const int32 Other = B.FindRef(Pair.Key);
			if (Pair.Value <= Other) continue;
			if (Differences < 3) AddInfo(FString::Printf(TEXT("%d more of %s %s"), Pair.Value - Other, *Pair.Key.Left(200), Side));
			Differences += Pair.Value - Other;
		}
	};
	Count(Tiled, Built, TEXT("in the dragged tiles"));
	Count(Built, Tiled, TEXT("in the whole build"));
	TestEqual(TEXT("dragged in tiles against whole: decal instances that differ"), Differences, 0);
	return true;
}

#endif
