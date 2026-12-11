#include "CSCityGroundRoads.h"

#include "CSCityGroundEnclosure.h"
#include "ComputeShaderGenerateHelper.h"
#include "CSRoadMapCpu.h"
#include "CSRoadMapGpu.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderParameterStruct.h"

// A tile's road rows written (CSCityGroundRoads.usf), a thread group a tile.
class FCSCityGroundRoadRowsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundRoadRowsCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundRoadRowsCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundEnclosureParameters, Enclosure)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundRoadTiles)
		SHADER_PARAMETER(uint32, GroundRoadNumTiles)
		SHADER_PARAMETER(uint32, GroundRoadGroupsX)
		SHADER_PARAMETER(FUintVector4, GroundRoadRoom)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, GroundRoadSurfacesOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, GroundRoadBordersOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, GroundRoadInfoOut)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundRoadRowsCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundRoads.usf", "GroundRoadRowsCS", SF_Compute);

// Each tile's road rows hashed for its fingerprint (CSCityGroundFingerprint.usf, GROUND_FP_ROADS), a thread group a tile.
class FCSCityGroundRoadHashCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSCityGroundRoadHashCS);
	SHADER_USE_PARAMETER_STRUCT(FCSCityGroundRoadHashCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSCityGroundEnclosureParameters, Enclosure)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, GroundRoadTiles)
		SHADER_PARAMETER(uint32, GroundRoadNumTiles)
		SHADER_PARAMETER(uint32, GroundRoadGroupsX)
		SHADER_PARAMETER(uint32, GroundRoadNonce)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, GroundRoadPrintsOut)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("GROUND_FP_ROADS"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSCityGroundRoadHashCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSCityGroundFingerprint.usf", "GroundRoadHashCS", SF_Compute);

namespace CSCity
{
namespace
{
// A tile's rows' groups a row of a dispatch, at the most.
constexpr int32 CSCityGroundRoads_GroupsX = 65535;
}

FVector4f GroundRoadTile(const FVector2D& Middle, double Size, const FVector2D& MapOrigin)
{
	return FVector4f(float(Middle.X - MapOrigin.X), float(Middle.Y - MapOrigin.Y), float(Size * 0.5), 0.0f);
}

FVector2D GroundTileMiddle(const FIntPoint& Key, double TileCm)
{
	return FVector2D(Key.X * TileCm, Key.Y * TileCm) + FVector2D(TileCm * 0.5);
}

uint32 GroundRoadRoomFor(uint32 Rows)
{
	const uint64 Wanted = FMath::Max<uint64>(uint64(Rows) + uint64(Rows) / 4u, GroundRoadRowsFirst);
	return uint32(FMath::Min<uint64>(FMath::RoundUpToPowerOfTwo64(Wanted), GroundRoadRowsMax));
}

float GroundRoadOrderedToFloat(uint32 Bits)
{
	const uint32 U = (Bits & 0x80000000u) != 0u ? (Bits & 0x7FFFFFFFu) : ~Bits;
	float Out;
	FMemory::Memcpy(&Out, &U, sizeof(Out));
	return Out;
}

FUintVector2 FGroundRoadRoom::Get() const
{
	return FUintVector2(GroundRoadRoomFor(Quads.load(std::memory_order_relaxed)), GroundRoadRoomFor(Borders.load(std::memory_order_relaxed)));
}

void FGroundRoadRoom::Saw(uint32 InQuads, uint32 InBorders)
{
	uint32 Was = Quads.load(std::memory_order_relaxed);
	while (InQuads > Was && !Quads.compare_exchange_weak(Was, InQuads, std::memory_order_relaxed)) {}
	Was = Borders.load(std::memory_order_relaxed);
	while (InBorders > Was && !Borders.compare_exchange_weak(Was, InBorders, std::memory_order_relaxed)) {}
}

FGroundRoadRowsRdg AddGroundRoadRowsPass(FRDGBuilder& GraphBuilder, const CSRoad::FRoadMapGpuData* Map, const FVector4f& Tile, FUintVector2 Room, FGroundRoadRows* Kept, bool bReadable,
	FGroundEnclosureGpu* Enclosure)
{
	Room = FUintVector2(FMath::Clamp(Room.X, 1u, GroundRoadRowsMax), FMath::Clamp(Room.Y, 1u, GroundRoadRowsMax));
	FRDGBufferDesc SurfacesDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Room.X * 4u);
	FRDGBufferDesc BordersDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), Room.Y * 2u);
	// The info goes back with the counts (copied into their readback).
	FRDGBufferDesc InfoDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), GroundRoadInfoWords);
	InfoDesc.Usage |= EBufferUsageFlags::SourceCopy;
	if (bReadable)
	{
		SurfacesDesc.Usage |= EBufferUsageFlags::SourceCopy;
		BordersDesc.Usage |= EBufferUsageFlags::SourceCopy;
	}
	FGroundRoadRowsRdg Out;
	Out.Surfaces = GraphBuilder.CreateBuffer(SurfacesDesc, TEXT("CSCityGroundRoads.Surfaces"));
	Out.Borders = GraphBuilder.CreateBuffer(BordersDesc, TEXT("CSCityGroundRoads.Borders"));
	Out.Info = GraphBuilder.CreateBuffer(InfoDesc, TEXT("CSCityGroundRoads.Info"));
	FCSCityGroundRoadRowsCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundRoadRowsCS::FParameters>();
	// The map's own frame: the passes take the tile's place in it themselves (Tile).
	CSRoad::SetRoadMapParameters(GraphBuilder, Map, Map ? Map->Origin : FVector2D::ZeroVector, Params->RoadMap);
	SetGroundEnclosureParameters(GraphBuilder, Enclosure, Map, Params->Enclosure);
	const TArray<FVector4f> Tiles = { Tile };
	Params->GroundRoadTiles = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Tiles, TEXT("CSCityGroundRoads.Tiles"), false, true).SRV;
	Params->GroundRoadNumTiles = 1u;
	Params->GroundRoadGroupsX = 1u;
	Params->GroundRoadRoom = FUintVector4(Room.X, Room.Y, 0u, 0u);
	Params->GroundRoadSurfacesOut = GraphBuilder.CreateUAV(Out.Surfaces);
	Params->GroundRoadBordersOut = GraphBuilder.CreateUAV(Out.Borders);
	Params->GroundRoadInfoOut = GraphBuilder.CreateUAV(Out.Info);
	TShaderMapRef<FCSCityGroundRoadRowsCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundRoads.Rows"), Shader, Params, FIntVector(1, 1, 1));
	if (Kept)
	{
		GraphBuilder.QueueBufferExtraction(Out.Surfaces, &Kept->Surfaces, ERHIAccess::SRVMask);
		GraphBuilder.QueueBufferExtraction(Out.Borders, &Kept->Borders, ERHIAccess::SRVMask);
		GraphBuilder.QueueBufferExtraction(Out.Info, &Kept->Info, ERHIAccess::SRVMask);
		Kept->Room = Room;
	}
	return Out;
}

FRDGBufferRef AddGroundRoadHashPass(FRDGBuilder& GraphBuilder, const CSRoad::FRoadMapGpuData* Map, TConstArrayView<FVector4f> Tiles, uint32 Nonce, FGroundEnclosureGpu* Enclosure)
{
	const int32 Count = Tiles.Num();
	const FRDGBufferRef Prints = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), uint32(FMath::Max(Count, 1)) * 4u), TEXT("CSCityGroundRoads.Prints"));
	if (Count == 0)
	{
		AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Prints), 0u);
		return Prints;
	}
	FCSCityGroundRoadHashCS::FParameters* Params = GraphBuilder.AllocParameters<FCSCityGroundRoadHashCS::FParameters>();
	CSRoad::SetRoadMapParameters(GraphBuilder, Map, Map ? Map->Origin : FVector2D::ZeroVector, Params->RoadMap);
	SetGroundEnclosureParameters(GraphBuilder, Enclosure, Map, Params->Enclosure);
	const TArray<FVector4f> Rows(Tiles.GetData(), Count);
	Params->GroundRoadTiles = CSHelper::CreateUploadedStructuredBuffer<FVector4f>(GraphBuilder, Rows, TEXT("CSCityGroundRoads.Tiles"), false, true).SRV;
	// A group a tile, in rows of at most 65535.
	const int32 GroupsX = FMath::Min(Count, CSCityGroundRoads_GroupsX);
	Params->GroundRoadNumTiles = uint32(Count);
	Params->GroundRoadGroupsX = uint32(GroupsX);
	Params->GroundRoadNonce = Nonce;
	Params->GroundRoadPrintsOut = GraphBuilder.CreateUAV(Prints);
	TShaderMapRef<FCSCityGroundRoadHashCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSCityGroundRoads.Hash (%d tiles)", Count), Shader, Params, FIntVector(GroupsX, FMath::DivideAndRoundUp(Count, GroupsX), 1));
	return Prints;
}

FGroundRoadRowsRead ReadGroundRoadRowsForTest(const TSharedPtr<const CSRoad::FRoadMapGpuData>& Map, const FVector2D& Middle, double Size, FUintVector2 InRoom,
	const TSharedPtr<FGroundEnclosureGpu, ESPMode::ThreadSafe>& Enclosure)
{
	FGroundRoadRowsRead Out;
	// As AddGroundRoadRowsPass takes it.
	const FUintVector2 Room(FMath::Clamp(InRoom.X, 1u, GroundRoadRowsMax), FMath::Clamp(InRoom.Y, 1u, GroundRoadRowsMax));
	ENQUEUE_RENDER_COMMAND(CSCityGroundRoadsReadForTest)([Map, Middle, Size, Room, Enclosure, &Out](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSCityGroundRoads.ReadForTest"));
		const FVector4f Tile = GroundRoadTile(Middle, Size, Map ? Map->Origin : FVector2D::ZeroVector);
		const FGroundRoadRowsRdg Rows = AddGroundRoadRowsPass(GraphBuilder, Map.Get(), Tile, Room, nullptr, true, Enclosure.Get());
		FRHIGPUBufferReadback SurfacesBack(TEXT("CSCityGroundRoads.SurfacesReadback"));
		FRHIGPUBufferReadback BordersBack(TEXT("CSCityGroundRoads.BordersReadback"));
		FRHIGPUBufferReadback InfoBack(TEXT("CSCityGroundRoads.InfoReadback"));
		AddEnqueueCopyPass(GraphBuilder, &SurfacesBack, Rows.Surfaces, uint64(Room.X) * 4u * sizeof(FVector4f));
		AddEnqueueCopyPass(GraphBuilder, &BordersBack, Rows.Borders, uint64(Room.Y) * 2u * sizeof(FVector4f));
		AddEnqueueCopyPass(GraphBuilder, &InfoBack, Rows.Info, GroundRoadInfoWords * sizeof(uint32));
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (FRHIGPUBufferReadback* Back : { &SurfacesBack, &BordersBack, &InfoBack }) for (int32 Round = 0; Round < 1000 && !Back->IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const void* Data = InfoBack.Lock(GroundRoadInfoWords * sizeof(uint32)))
		{
			FMemory::Memcpy(Out.Info, Data, GroundRoadInfoWords * sizeof(uint32));
			InfoBack.Unlock();
		}
		const uint32 Quads = FMath::Min(Out.Info[0], Room.X);
		const uint32 Pieces = FMath::Min(Out.Info[1], Room.Y);
		if (const void* Data = SurfacesBack.Lock(uint32(Room.X * 4u * sizeof(FVector4f))))
		{
			Out.Surfaces.SetNumUninitialized(int32(Quads * 4u));
			if (Quads > 0) FMemory::Memcpy(Out.Surfaces.GetData(), Data, Quads * 4u * sizeof(FVector4f));
			SurfacesBack.Unlock();
		}
		if (const void* Data = BordersBack.Lock(uint32(Room.Y * 2u * sizeof(FVector4f))))
		{
			Out.Borders.SetNumUninitialized(int32(Pieces * 2u));
			if (Pieces > 0) FMemory::Memcpy(Out.Borders.GetData(), Data, Pieces * 2u * sizeof(FVector4f));
			BordersBack.Unlock();
		}
	});
	FlushRenderingCommands();
	return Out;
}
}

// The CPU's twin of CSCityGroundRoads.ush, step for step in floats, compiled precise as CSRoadMapCpu.cpp is (what decides and what is written are
// products, sums, differences and comparisons: bit for bit the GPU's).
#if defined(_MSC_VER) || defined(__clang__)
#pragma float_control(precise, on, push)
#endif

namespace CSCity
{
namespace
{
uint32 CSCityGroundRoads_AsUint(float Value)
{
	uint32 Bits;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	return Bits;
}

// HLSL's min and max (a NaN gives way to the other).
float CSCityGroundRoads_Min(float A, float B)
{
	if (A != A) return B;
	if (B != B) return A;
	return A < B ? A : B;
}

float CSCityGroundRoads_Max(float A, float B)
{
	if (A != A) return B;
	if (B != B) return A;
	return A > B ? A : B;
}

uint32 CSCityGroundRoads_Ordered(float Z)
{
	const uint32 U = CSCityGroundRoads_AsUint(Z);
	return (U & 0x80000000u) != 0u ? ~U : (U | 0x80000000u);
}

bool CSCityGroundRoads_Sane(const FVector3f& P)
{
	return CSRoad::RoadMapFiniteCpu(P.X) && CSRoad::RoadMapFiniteCpu(P.Y) && CSRoad::RoadMapFiniteCpu(P.Z) && FMath::Abs(P.X) < 1.0e7f && FMath::Abs(P.Y) < 1.0e7f
		&& FMath::Abs(P.Z) < 1.0e7f;
}

// The shader's GroundRoadBorderStrip.
uint32 CSCityGroundRoads_BorderStrip(uint32 Border, bool& bOutRight)
{
	bOutRight = ((0xAAu >> Border) & 1u) != 0u;
	return (0x87321100u >> (Border * 4u)) & 15u;
}
}

FGroundRoadRowsRead GroundRoadRowsCpu(const CSRoad::FRoadMapMirror& Mirror, const FVector2D& Middle, double Size, const FGroundEnclosureCpu* Enclosure)
{
	using namespace CSRoad;
	FGroundRoadRowsRead Out;
	Out.Info[4] = 0xFFFFFFFFu;
	if (Mirror.RoadSlots == 0 || Mirror.Roads.Num() < int32(Mirror.RoadSlots * RoadMapRoadStride)) return Out;
	const FVector4f Tile = GroundRoadTile(Middle, Size, Mirror.Origin);
	uint32 Flags = 0u;
	// The enclosures' band (GroundEnclosureBandWidth; none: 0, every reach as before).
	const float Band = Enclosure ? Enclosure->BandWidth() : 0.0f;
	// The gather: the shader's region and cells, each road once where the grid bins it.
	const float Far = Tile.Z + 1500.0f + 5000.0f + Band;
	const FVector2f Lo(Tile.X - Far, Tile.Y - Far);
	const FVector2f Hi(Tile.X + Far, Tile.Y + Far);
	const float Inv = RoadMapInvCellCpu();
	const FIntPoint First(RoadMapCellOfCpu(Lo.X * Inv), RoadMapCellOfCpu(Lo.Y * Inv));
	FIntPoint Last(RoadMapCellOfCpu(Hi.X * Inv), RoadMapCellOfCpu(Hi.Y * Inv));
	if (Last.X - First.X >= GroundRoadCellsMax || Last.Y - First.Y >= GroundRoadCellsMax)
	{
		Flags |= GroundRoadFlag::CellsPast;
		Last = FIntPoint(FMath::Min(Last.X, First.X + GroundRoadCellsMax - 1), FMath::Min(Last.Y, First.Y + GroundRoadCellsMax - 1));
	}
	struct FRoad
	{
		uint32 Slot = 0;
		FVector4f Key = FVector4f::Zero();
	};
	TArray<FRoad> Roads;
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
	{
		const FVector4f* Record = RoadMapRecordCpu(Mirror, Slot);
		if (!Record) continue;
		const uint32 RoadFlags = RoadMapFlagsCpu(Record);
		if ((RoadFlags & RoadMapFlag::Valid) == 0u || (RoadFlags & (RoadMapFlag::Elevated | RoadMapFlag::Tunnel)) != 0u) continue;
		const FVector4f& Box = Record[1];
		if (!RoadMapIsBinnedCpu(Box)) continue;
		const float Half = CSCityGroundRoads_Min(Record[2].Z, 5000.0f);
		const float Wide = Enclosure && Enclosure->Bands(Slot) ? Band : 0.0f;
		const float Reach = Tile.Z + 1500.0f + CSCityGroundRoads_Max(Half, 0.0f) + Wide;
		const FVector2f RoadLo(Tile.X - Reach, Tile.Y - Reach);
		const FVector2f RoadHi(Tile.X + Reach, Tile.Y + Reach);
		if (Box.X > RoadHi.X || Box.Y > RoadHi.Y || Box.Z < RoadLo.X || Box.W < RoadLo.Y) continue;
		const FIntPoint Own(RoadMapCellOfCpu(CSCityGroundRoads_Max(Box.X, Lo.X) * Inv), RoadMapCellOfCpu(CSCityGroundRoads_Max(Box.Y, Lo.Y) * Inv));
		if (Own.X > Last.X || Own.Y > Last.Y) continue;
		const FVector4f Key(Record[3].X, Record[3].Y, Record[5].Y, Record[5].Z);
		bool bFinite = true;
		for (const float V : { Key.X, Key.Y, Key.Z, Key.W, Box.X, Box.Y, Box.Z, Box.W }) bFinite &= RoadMapFiniteCpu(V);
		if (!bFinite)
		{
			Flags |= GroundRoadFlag::NotFinite;
			continue;
		}
		Roads.Add({ Slot, Key });
	}
	// The order: the centre curve's start and end, then the slot.
	Roads.Sort([](const FRoad& A, const FRoad& B)
	{
		if (A.Key.X != B.Key.X) return A.Key.X < B.Key.X;
		if (A.Key.Y != B.Key.Y) return A.Key.Y < B.Key.Y;
		if (A.Key.Z != B.Key.Z) return A.Key.Z < B.Key.Z;
		if (A.Key.W != B.Key.W) return A.Key.W < B.Key.W;
		return A.Slot < B.Slot;
	});
	if (Roads.Num() > GroundRoadsMax)
	{
		Flags |= GroundRoadFlag::RoadsPast;
		Roads.SetNum(GroundRoadsMax);
	}
	uint32 ZLow = 0xFFFFFFFFu;
	uint32 ZHigh = 0u;
	for (const FRoad& Road : Roads)
	{
		const FVector4f* Record = RoadMapRecordCpu(Mirror, Road.Slot);
		const uint32 RoadFlags = RoadMapFlagsCpu(Record);
		const float Half = CSCityGroundRoads_Min(Record[2].Z, 5000.0f);
		const float Reach = Tile.Z + 1500.0f + CSCityGroundRoads_Max(Half, 0.0f);
		const float Low = -Reach;
		const float Window = Tile.Z + 1500.0f;
		auto Relative = [&Tile](const FVector3f& P) { return FVector3f(P.X - Tile.X, P.Y - Tile.Y, P.Z); };
		for (uint32 Strip = 0; Strip < RoadMapStrips; Strip++)
		{
			if ((RoadFlags & (1u << (RoadMapStripShift + Strip))) == 0u) continue;
			uint32 LeftK = 0;
			uint32 RightK = 0;
			RoadMapStripCurvesCpu(Strip, LeftK, RightK);
			const FRoadMapCpuCurve L = RoadMapCurveCpu(Record, LeftK);
			const FRoadMapCpuCurve R = RoadMapCurveCpu(Record, RightK);
			const uint32 Steps = RoadMapStripStepsCpu(Record, Strip);
			FVector3f L0 = L.A;
			FVector3f R0 = R.A;
			for (uint32 S = 1; S <= Steps; S++)
			{
				const FVector3f L1 = RoadMapChordPointCpu(L, S, Steps);
				const FVector3f R1 = RoadMapChordPointCpu(R, S, Steps);
				const FVector3f C[4] = { Relative(L0), Relative(R0), Relative(R1), Relative(L1) };
				L0 = L1;
				R0 = R1;
				if (!CSCityGroundRoads_Sane(C[0]) || !CSCityGroundRoads_Sane(C[1]) || !CSCityGroundRoads_Sane(C[2]) || !CSCityGroundRoads_Sane(C[3]))
				{
					Flags |= GroundRoadFlag::NotFinite;
					continue;
				}
				const float LoX = FMath::Min(FMath::Min(C[0].X, C[1].X), FMath::Min(C[2].X, C[3].X));
				const float LoY = FMath::Min(FMath::Min(C[0].Y, C[1].Y), FMath::Min(C[2].Y, C[3].Y));
				const float HiX = FMath::Max(FMath::Max(C[0].X, C[1].X), FMath::Max(C[2].X, C[3].X));
				const float HiY = FMath::Max(FMath::Max(C[0].Y, C[1].Y), FMath::Max(C[2].Y, C[3].Y));
				if (HiX < Low || HiY < Low || LoX > Reach || LoY > Reach) continue;
				for (const FVector3f& P : C) Out.Surfaces.Add(FVector4f(P.X, P.Y, P.Z, 0.0f));
			}
		}
		for (uint32 Border = 0; Border < RoadMapBorders; Border++)
		{
			if ((RoadFlags & (1u << (RoadMapBorderShift + Border))) == 0u) continue;
			bool bRight = false;
			const uint32 Strip = CSCityGroundRoads_BorderStrip(Border, bRight);
			uint32 LeftK = 0;
			uint32 RightK = 0;
			RoadMapStripCurvesCpu(Strip, LeftK, RightK);
			const FRoadMapCpuCurve K = RoadMapCurveCpu(Record, bRight ? RightK : LeftK);
			const uint32 Steps = RoadMapStripStepsCpu(Record, Strip);
			// The shader's: what its side is to the ground, how far past the reach its band takes it.
			const uint32 Code = Enclosure ? Enclosure->CodeOfBorder(Road.Slot, Border) : 0u;
			const float Wide = (Code & GroundEnclosureCode::Band) != 0u ? Band : 0.0f;
			const float Further = Reach + Wide;
			const float FurtherLow = -Further;
			FVector3f P0 = K.A;
			for (uint32 S = 1; S <= Steps; S++)
			{
				const FVector3f P1 = RoadMapChordPointCpu(K, S, Steps);
				const FVector3f A = Relative(P0);
				const FVector3f B = Relative(P1);
				P0 = P1;
				if (!CSCityGroundRoads_Sane(A) || !CSCityGroundRoads_Sane(B))
				{
					Flags |= GroundRoadFlag::NotFinite;
					continue;
				}
				if (FMath::Max(A.X, B.X) < FurtherLow || FMath::Max(A.Y, B.Y) < FurtherLow || FMath::Min(A.X, B.X) > Further || FMath::Min(A.Y, B.Y) > Further) continue;
				const bool bNear = !(FMath::Max(A.X, B.X) < Low || FMath::Max(A.Y, B.Y) < Low || FMath::Min(A.X, B.X) > Reach || FMath::Min(A.Y, B.Y) > Reach);
				if (bNear && Enclosure && GroundEnclosureMeetsSquareCpu(FVector2f(A.X, A.Y), FVector2f(B.X, B.Y), Window)) Flags |= (Code & GroundEnclosureCode::Enclosed) != 0u ? GroundRoadFlag::Enclosed : GroundRoadFlag::Open;
				Out.Borders.Add(FVector4f(A.X, A.Y, A.Z, float(bNear ? Code : (Code | GroundEnclosureCode::BandOnly))));
				Out.Borders.Add(FVector4f(B.X, B.Y, B.Z, Wide));
				// A band-only piece is no part of the z range.
				if (!bNear) continue;
				ZLow = FMath::Min(ZLow, FMath::Min(CSCityGroundRoads_Ordered(A.Z), CSCityGroundRoads_Ordered(B.Z)));
				ZHigh = FMath::Max(ZHigh, FMath::Max(CSCityGroundRoads_Ordered(A.Z), CSCityGroundRoads_Ordered(B.Z)));
			}
		}
	}
	// No piece in the window to say which ground it holds: the rims' winding round its middle (the shader's tail).
	if (Enclosure && (Flags & (GroundRoadFlag::Enclosed | GroundRoadFlag::Open)) == 0u) Flags |= Enclosure->WindingAt(Mirror, FVector2f(Tile.X, Tile.Y)) >= 1 ? GroundRoadFlag::Enclosed : GroundRoadFlag::Open;
	const uint32 Quads = uint32(Out.Surfaces.Num() / 4);
	const uint32 Pieces = uint32(Out.Borders.Num() / 2);
	Out.Info[0] = Quads;
	Out.Info[1] = Pieces;
	Out.Info[2] = Quads;
	Out.Info[3] = Pieces;
	Out.Info[4] = ZLow;
	Out.Info[5] = ZHigh;
	Out.Info[6] = Flags;
	Out.Info[7] = uint32(Roads.Num());
	return Out;
}

bool GroundRowsDefaultAt(const FGroundRoadRowsRead& Rows, const FVector2f& P, float Size)
{
	const uint32 Flags = Rows.Info[6];
	if ((Flags & (GroundRoadFlag::Enclosed | GroundRoadFlag::Open)) == 0u) return false;
	const int32 Pieces = Rows.Borders.Num() / 2;
	// The shader's GroundBorderCode.
	auto CodeOf = [&Rows](int32 E)
	{
		const float Code = Rows.Borders[E * 2].W;
		return Code >= 0.5f && Code < 255.5f ? uint32(Code + 0.5f) : 0u;
	};
	// A band (GroundRoadAt's bBand): the pieces only the band reaches too.
	for (int32 E = 0; E < Pieces; E++)
	{
		if ((CodeOf(E) & GroundEnclosureCode::Band) == 0u) continue;
		const FVector2f A(Rows.Borders[E * 2].X, Rows.Borders[E * 2].Y);
		const FVector2f AB = FVector2f(Rows.Borders[E * 2 + 1].X, Rows.Borders[E * 2 + 1].Y) - A;
		const float T = FMath::Clamp(FVector2f::DotProduct(P - A, AB) / FMath::Max(FVector2f::DotProduct(AB, AB), 1e-4f), 0.0f, 1.0f);
		if (FVector2f::Distance(P, A + AB * T) <= Rows.Borders[E * 2 + 1].W) return true;
	}
	// GroundEnclosedAt: none in the window, no; nothing but, yes; both, the side of the piece nearest it of those that meet the window, each cut
	// to it (Liang-Barsky; for a point past it, of the piece nearest).
	if ((Flags & GroundRoadFlag::Enclosed) == 0u) return false;
	if ((Flags & GroundRoadFlag::Open) == 0u) return true;
	const float Reach = Size * 0.5f + 1500.0f;
	const FVector2f Lo(-Reach, -Reach);
	const FVector2f Hi(Reach, Reach);
	const bool bIn = P.X >= Lo.X && P.Y >= Lo.Y && P.X <= Hi.X && P.Y <= Hi.Y;
	float Best = 1e30f;
	uint32 BestCode = 0u;
	for (int32 E = 0; E < Pieces; E++)
	{
		const uint32 Code = CodeOf(E);
		if ((Code & GroundEnclosureCode::BandOnly) != 0u) continue;
		FVector2f A(Rows.Borders[E * 2].X, Rows.Borders[E * 2].Y);
		FVector2f B(Rows.Borders[E * 2 + 1].X, Rows.Borders[E * 2 + 1].Y);
		if (bIn)
		{
			const FVector2f D = B - A;
			float T0 = 0.0f;
			float T1 = 1.0f;
			bool bMeets = true;
			for (int32 Axis = 0; Axis < 2; Axis++)
			{
				if (FMath::Abs(D[Axis]) < 1e-4f)
				{
					if (A[Axis] < Lo[Axis] || A[Axis] > Hi[Axis]) bMeets = false;
					continue;
				}
				const float Ta = (Lo[Axis] - A[Axis]) / D[Axis];
				const float Tb = (Hi[Axis] - A[Axis]) / D[Axis];
				T0 = FMath::Max(T0, FMath::Min(Ta, Tb));
				T1 = FMath::Min(T1, FMath::Max(Ta, Tb));
			}
			if (!bMeets || T0 > T1) continue;
			B = A + D * T1;
			A = A + D * T0;
		}
		const FVector2f AB = B - A;
		const float T = FMath::Clamp(FVector2f::DotProduct(P - A, AB) / FMath::Max(FVector2f::DotProduct(AB, AB), 1e-4f), 0.0f, 1.0f);
		const float Dist = FVector2f::Distance(P, A + AB * T);
		if (!(Dist < Best)) continue;
		Best = Dist;
		BestCode = Code;
	}
	return (BestCode & GroundEnclosureCode::Enclosed) != 0u;
}

void GroundFillPieces(const CSRoad::FRoadMapMirror& Mirror, TArray<FGroundRoad>& Out)
{
	using namespace CSRoad;
	if (Mirror.RoadSlots == 0 || Mirror.Roads.Num() < int32(Mirror.RoadSlots * RoadMapRoadStride)) return;
	const FVector Origin(Mirror.Origin, 0.0);
	auto World = [&Origin](const FVector3f& P) { return FVector(P) + Origin; };
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
	{
		const FVector4f* Record = RoadMapRecordCpu(Mirror, Slot);
		if (!Record) continue;
		const uint32 Flags = RoadMapFlagsCpu(Record);
		if ((Flags & RoadMapFlag::Valid) == 0u || (Flags & (RoadMapFlag::Elevated | RoadMapFlag::Tunnel)) != 0u) continue;
		// Its grade: the steepest leg of its centre curve's control polygon over a metre of run (as the network's curve was taken).
		const FRoadMapCpuCurve Centre = RoadMapCurveCpu(Record, 0u);
		const FVector Control[4] = { World(Centre.A), World(Centre.B), World(Centre.C), World(Centre.D) };
		double Grade = 0.0;
		for (int32 I = 0; I < 3; I++)
		{
			const double Run = FVector2D::Distance(FVector2D(Control[I]), FVector2D(Control[I + 1]));
			if (Run > 100.0) Grade = FMath::Max(Grade, FMath::Abs(Control[I + 1].Z - Control[I].Z) / Run);
		}
		// Its driving strips: its halves (0, 1), its junction shares' halves (2, 3 at its start, 7, 8 at its end).
		for (const uint32 Strip : { 0u, 1u, 2u, 3u, 7u, 8u })
		{
			if ((Flags & (1u << (RoadMapStripShift + Strip))) == 0u) continue;
			uint32 LeftK = 0;
			uint32 RightK = 0;
			RoadMapStripCurvesCpu(Strip, LeftK, RightK);
			const FRoadMapCpuCurve L = RoadMapCurveCpu(Record, LeftK);
			const FRoadMapCpuCurve R = RoadMapCurveCpu(Record, RightK);
			const uint32 Steps = RoadMapStripStepsCpu(Record, Strip);
			FVector L0 = World(L.A);
			FVector R0 = World(R.A);
			for (uint32 S = 1; S <= Steps; S++)
			{
				const FVector L1 = World(RoadMapChordPointCpu(L, S, Steps));
				const FVector R1 = World(RoadMapChordPointCpu(R, S, Steps));
				const double HalfA = FVector2D::Distance(FVector2D(L0), FVector2D(R0)) * 0.5;
				const double HalfB = FVector2D::Distance(FVector2D(L1), FVector2D(R1)) * 0.5;
				if (FMath::IsFinite(HalfA) && FMath::IsFinite(HalfB) && FMath::IsFinite(L1.Z + R1.Z + L0.Z + R0.Z))
				{
					FGroundRoad& Piece = Out.AddDefaulted_GetRef();
					Piece.A = FVector((FVector2D(L0) + FVector2D(R0)) * 0.5, FMath::Min(L0.Z, R0.Z));
					Piece.B = FVector((FVector2D(L1) + FVector2D(R1)) * 0.5, FMath::Min(L1.Z, R1.Z));
					Piece.HalfWidth = FMath::Min(HalfA, HalfB);
					Piece.Grade = Grade;
				}
				L0 = L1;
				R0 = R1;
			}
		}
	}
}

void GroundFillBorders(const CSRoad::FRoadMapMirror& Mirror, const FGroundEnclosureCpu& Enclosure, TArray<FGroundFillBorder>& Out)
{
	using namespace CSRoad;
	if (Mirror.RoadSlots == 0 || Mirror.Roads.Num() < int32(Mirror.RoadSlots * RoadMapRoadStride)) return;
	const float Band = Enclosure.BandWidth();
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++)
	{
		const FVector4f* Record = RoadMapRecordCpu(Mirror, Slot);
		if (!Record) continue;
		const uint32 Flags = RoadMapFlagsCpu(Record);
		if ((Flags & RoadMapFlag::Valid) == 0u || (Flags & (RoadMapFlag::Elevated | RoadMapFlag::Tunnel)) != 0u) continue;
		for (uint32 Border = 0; Border < RoadMapBorders; Border++)
		{
			if ((Flags & (1u << (RoadMapBorderShift + Border))) == 0u) continue;
			bool bRight = false;
			const uint32 Strip = CSCityGroundRoads_BorderStrip(Border, bRight);
			uint32 LeftK = 0;
			uint32 RightK = 0;
			RoadMapStripCurvesCpu(Strip, LeftK, RightK);
			const FRoadMapCpuCurve K = RoadMapCurveCpu(Record, bRight ? RightK : LeftK);
			const uint32 Steps = RoadMapStripStepsCpu(Record, Strip);
			const uint32 Code = Enclosure.CodeOfBorder(Slot, Border);
			const float Wide = (Code & GroundEnclosureCode::Band) != 0u ? Band : 0.0f;
			FVector3f P0 = K.A;
			for (uint32 S = 1; S <= Steps; S++)
			{
				const FVector3f P1 = RoadMapChordPointCpu(K, S, Steps);
				const FVector3f A = P0;
				P0 = P1;
				if (!CSCityGroundRoads_Sane(A) || !CSCityGroundRoads_Sane(P1)) continue;
				FGroundFillBorder& Piece = Out.AddDefaulted_GetRef();
				Piece.A = FVector2D(A.X, A.Y) + Mirror.Origin;
				Piece.B = FVector2D(P1.X, P1.Y) + Mirror.Origin;
				Piece.Code = Code;
				Piece.Wide = Wide;
			}
		}
	}
}
}

#if defined(_MSC_VER) || defined(__clang__)
#pragma float_control(pop)
#endif
