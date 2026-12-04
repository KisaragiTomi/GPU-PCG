#include "CSRoadTerrainLayer.h"

#include "CSRoadCurves.h"
#include "CSRoadGpuGeometry.h"
#include "CSRoadGraph.h"
#include "CSRoadNet.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadNetworkFile.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "EngineUtils.h"
#include "GlobalShader.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Hash/xxhash.h"
#include "Landscape.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "ShaderParameterStruct.h"
#if WITH_EDITOR
#include "Editor.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "LandscapeComponent.h"
#include "LandscapeEditLayerMergeRenderContext.h"
#include "LandscapeEditLayerRendererState.h"
#include "LandscapeEditLayerTargetTypeState.h"
#include "LandscapeEditResourcesSubsystem.h"
#include "LandscapeInfo.h"
#include "LandscapeUtils.h"
#include "TextureResource.h"
#endif

namespace
{
// A piece's reach (its segment widened by its flat half width and the shoulder: a capsule), taken as its box (world cm).
FBox2D CSRoadTerrain_Reach(const CSRoad::FTerrainFootprint& Footprint, int32 I)
{
	const FVector4f& E = Footprint.Ends[I];
	const double R = Footprint.Heights[I].Z + Footprint.Shoulder;
	return FBox2D(FVector2D(FMath::Min(E.X, E.Z) - R, FMath::Min(E.Y, E.W) - R), FVector2D(FMath::Max(E.X, E.Z) + R, FMath::Max(E.Y, E.W) + R));
}

// A piece as the shader reads it (its ends and heights, 32 bytes), hashed, with its index in its footprint.
struct FCSRoadTerrain_Key
{
	uint64 Hash = 0;
	int32 Index = 0;
};

TArray<FCSRoadTerrain_Key> CSRoadTerrain_Keys(const CSRoad::FTerrainFootprint* Footprint)
{
	TArray<FCSRoadTerrain_Key> Keys;
	if (!Footprint) return Keys;
	Keys.SetNumUninitialized(Footprint->Ends.Num());
	for (int32 I = 0; I < Keys.Num(); I++)
	{
		const FVector4f Piece[2] = { Footprint->Ends[I], Footprint->Heights[I] };
		Keys[I].Hash = FXxHash64::HashBuffer(Piece, sizeof(Piece)).Hash;
		Keys[I].Index = I;
	}
	Keys.Sort([](const FCSRoadTerrain_Key& A, const FCSRoadTerrain_Key& B) { return A.Hash < B.Hash; });
	return Keys;
}

bool CSRoadTerrain_Same(const CSRoad::FTerrainFootprint& A, int32 IA, const CSRoad::FTerrainFootprint& B, int32 IB)
{
	return FMemory::Memcmp(&A.Ends[IA], &B.Ends[IB], sizeof(FVector4f)) == 0 && FMemory::Memcmp(&A.Heights[IA], &B.Heights[IB], sizeof(FVector4f)) == 0;
}

// Boxes kept apart at most (AddTerrainBox): past them, their union.
constexpr int32 CSRoadTerrain_MaxBoxes = 256;
// How long edits, settings and a snapshot hold before what waits for them goes (as the preview waits, ACSRoadNetworkActor::TickWork).
constexpr double CSRoadTerrain_SettleSeconds = 0.3;
}

static TAutoConsoleVariable<int32> CVarCSRoadTerrainRoadMap(TEXT("CSRoad.TerrainRoadMap"), 0,
	TEXT("1: the road network's terrain layer follows the road map (CSRoadMapGpu.h): each edit's components merged again as soon as its roads are\n")
	TEXT("in the map, the departure rule texel by texel. 0: it draws the footprint the whole preview makes once edits settle (CSRoadTerrainLayer.h)."),
	ECVF_Default);

#if WITH_EDITOR
static TAutoConsoleVariable<int32> CVarCSRoadTerrainFullMerge(TEXT("CSRoad.TerrainFullMerge"), 0,
	TEXT("1: whenever the ground the road network's terrain layer draws changes, the landscape merges every component again (what the\n")
	TEXT("merge of only the components within reach of the changed road pieces, 0, is checked against)."),
	ECVF_Default);

static TAutoConsoleVariable<int32> CVarCSRoadTerrainDeferCollision(TEXT("CSRoad.TerrainDeferCollision"), 1,
	TEXT("1: while edits go on, the terrain layer's merges (CSRoad.TerrainRoadMap 1) leave the landscape's collision, navigation and foliage as\n")
	TEXT("they were; once edits settle, the components merged meanwhile merge again with them. 0: every merge brings them along."),
	ECVF_Default);

static TAutoConsoleVariable<float> CVarCSRoadTerrainMergeInterval(TEXT("CSRoad.TerrainMergeInterval"), 0.0f,
	TEXT("The least time (ms) between two of the terrain layer's merges of the components an edit reaches (CSRoad.TerrainRoadMap 1); the edits\n")
	TEXT("meanwhile go with the next one. 0: as soon as the landscape has landed the last."),
	ECVF_Default);
#endif

namespace CSRoad
{
bool TerrainLayerReadsRoadMap()
{
	return CVarCSRoadTerrainRoadMap.GetValueOnGameThread() != 0;
}

void AddTerrainBox(TArray<FBox2D>& Boxes, FBox2D Box)
{
	if (!Box.bIsValid) return;
	for (int32 I = 0; I < Boxes.Num();)
	{
		if (!Boxes[I].Intersect(Box))
		{
			I++;
			continue;
		}
		// Grown by one it met: it may meet others it did not.
		Box += Boxes[I];
		Boxes.RemoveAtSwap(I);
		I = 0;
	}
	Boxes.Add(Box);
	if (Boxes.Num() <= CSRoadTerrain_MaxBoxes) return;
	FBox2D All(ForceInit);
	for (const FBox2D& One : Boxes) All += One;
	Boxes = { All };
}

TSharedRef<const FTerrainFootprint> MakeTerrainFootprint(const FGraph& Graph, const FGpuGeometryResult& Geometry, const FSavedTerrain* Terrain, const FTransform& NetworkToWorld, float Margin, float Shoulder)
{
	TSharedRef<FTerrainFootprint> Out = MakeShared<FTerrainFootprint>();
	Out->Shoulder = Shoulder;
	auto World = [&NetworkToWorld](const float3& P) { return NetworkToWorld.TransformPosition(FVector(P.x * 100.0, -P.z * 100.0, P.y * 100.0)); };
	// A stretch of road surface between its two borders (the GPU geometry's, at the heights the road is drawn at),
	// in pieces of about 4 m along its middle, each as wide as the borders there are apart. Pieces more than
	// MaxDeparture above or below the snapshot's ground (ramps CS2 does not call elevated) leave it alone.
	constexpr float MaxDeparture = 4.0f;
	auto AddStretch = [&](const Segment& Stretch)
	{
		const float Length = FMath::Max(Stretch.m_Length.x, Stretch.m_Length.y);
		if (!(Length > 0.01f)) return;
		const int32 Pieces = FMath::Clamp(FMath::CeilToInt32(Length / 4.0f), 1, 64);
		FVector From;
		float FromHalf = 0.0f;
		bool bFromOn = false;
		for (int32 K = 0; K <= Pieces; K++)
		{
			const float T = float(K) / Pieces;
			const float3 Left = MathUtils::Position(Stretch.m_Left, T);
			const float3 Right = MathUtils::Position(Stretch.m_Right, T);
			const float3 Middle = (Left + Right) * 0.5f;
			const bool bOn = !Terrain || FMath::Abs(Middle.y - Terrain->Sample(Middle)) <= MaxDeparture;
			const FVector To = World(Middle);
			const float Half = float(FVector2D::Distance(FVector2D(World(Left)), FVector2D(World(Right)))) * 0.5f + Margin;
			if (K > 0 && bOn && bFromOn)
			{
				Out->Ends.Add(FVector4f(From.X, From.Y, To.X, To.Y));
				Out->Heights.Add(FVector4f(From.Z, To.Z, FMath::Max(FromHalf, Half), 0.0f));
			}
			From = To;
			FromHalf = Half;
			bFromOn = bOn;
		}
	};
	for (const FRoadInstance& Road : Graph.Roads)
	{
		if (!Road.EdgeComposition || !Geometry.Edges.IsValidIndex(Road.Entity)) continue;
		// Bridges, viaducts and tunnels leave the ground alone.
		if (Road.EdgeComposition->Data.m_Flags.m_General & (CompositionFlags_General_Elevated | CompositionFlags_General_Tunnel)) continue;
		// The road's own stretch, then its share of the junctions at its ends.
		AddStretch(Geometry.Edges[Road.Entity].m_Start);
		AddStretch(Geometry.Edges[Road.Entity].m_End);
		for (const TArray<EdgeNodeGeometry>* Ends : { &Geometry.StartNodes, &Geometry.EndNodes })
		{
			if (!Ends->IsValidIndex(Road.Entity)) continue;
			AddStretch((*Ends)[Road.Entity].m_Left);
			AddStretch((*Ends)[Road.Entity].m_Right);
		}
	}
	const int32 Count = Out->Ends.Num();
	if (Count == 0) return Out;

	// Each piece in the squares its reach (a capsule, taken as its box) may cover.
	auto Reach = [&Out](int32 I) { return CSRoadTerrain_Reach(*Out, I); };
	for (int32 I = 0; I < Count; I++) Out->Bounds += Reach(I);
	Out->GridOrigin = FVector2f(Out->Bounds.Min);
	const FVector2D Extent = Out->Bounds.GetSize();
	Out->GridSize = FIntPoint(FMath::Max(1, FMath::CeilToInt32(Extent.X / Out->CellSize)), FMath::Max(1, FMath::CeilToInt32(Extent.Y / Out->CellSize)));
	auto Squares = [&Out, &Reach](int32 I)
	{
		const FBox2D Box = Reach(I);
		auto Square = [&Out](const FVector2D& P) { return FIntPoint(FMath::Clamp(FMath::FloorToInt32((P.X - Out->GridOrigin.X) / Out->CellSize), 0, Out->GridSize.X - 1), FMath::Clamp(FMath::FloorToInt32((P.Y - Out->GridOrigin.Y) / Out->CellSize), 0, Out->GridSize.Y - 1)); };
		return FIntRect(Square(Box.Min), Square(Box.Max));
	};
	Out->CellStart.SetNumZeroed(Out->GridSize.X * Out->GridSize.Y + 1);
	for (int32 I = 0; I < Count; I++)
	{
		const FIntRect Rect = Squares(I);
		for (int32 Y = Rect.Min.Y; Y <= Rect.Max.Y; Y++) for (int32 X = Rect.Min.X; X <= Rect.Max.X; X++) Out->CellStart[Y * Out->GridSize.X + X + 1]++;
	}
	for (int32 S = 1; S < Out->CellStart.Num(); S++) Out->CellStart[S] += Out->CellStart[S - 1];
	Out->CellPieces.SetNumUninitialized(Out->CellStart.Last());
	TArray<uint32> Next = Out->CellStart;
	for (int32 I = 0; I < Count; I++)
	{
		const FIntRect Rect = Squares(I);
		for (int32 Y = Rect.Min.Y; Y <= Rect.Max.Y; Y++) for (int32 X = Rect.Min.X; X <= Rect.Max.X; X++) Out->CellPieces[Next[Y * Out->GridSize.X + X]++] = uint32(I);
	}

	FXxHash64Builder Hash;
	Hash.Update(Out->Ends.GetData(), Out->Ends.Num() * sizeof(FVector4f));
	Hash.Update(Out->Heights.GetData(), Out->Heights.Num() * sizeof(FVector4f));
	Hash.Update(&Shoulder, sizeof(Shoulder));
	Out->Hash = Hash.Finalize().Hash;
	return Out;
}

void ChangedTerrainReach(const FTerrainFootprint* Before, const FTerrainFootprint* After, TArray<FBox2D>& OutBoxes)
{
	OutBoxes.Reset();
	// Both lists by hash, walked side by side: a piece met in one only (or, at equal hashes, not the same bits) is a change.
	const TArray<FCSRoadTerrain_Key> Was = CSRoadTerrain_Keys(Before);
	const TArray<FCSRoadTerrain_Key> Now = CSRoadTerrain_Keys(After);
	int32 A = 0;
	int32 B = 0;
	while (A < Was.Num() || B < Now.Num())
	{
		if (B == Now.Num() || (A < Was.Num() && Was[A].Hash < Now[B].Hash))
		{
			OutBoxes.Add(CSRoadTerrain_Reach(*Before, Was[A++].Index));
			continue;
		}
		if (A == Was.Num() || Now[B].Hash < Was[A].Hash)
		{
			OutBoxes.Add(CSRoadTerrain_Reach(*After, Now[B++].Index));
			continue;
		}
		if (!CSRoadTerrain_Same(*Before, Was[A].Index, *After, Now[B].Index))
		{
			OutBoxes.Add(CSRoadTerrain_Reach(*Before, Was[A].Index));
			OutBoxes.Add(CSRoadTerrain_Reach(*After, Now[B].Index));
		}
		A++;
		B++;
	}
}

#if WITH_EDITOR
bool LandLandscapeEdits(ALandscape& Landscape)
{
	// A merge's results come back a frame or more after it: each round lands the readbacks (waiting for the GPU), then
	// merges what is asked for.
	for (int32 Round = 0; Round < 8 && !Landscape.IsUpToDate(); Round++) Landscape.ForceUpdateLayersContent();
	return Landscape.IsUpToDate();
}

void ForEachLandscapeHeightmap(ALandscape& Landscape, TFunctionRef<void(const UTexture2D& Heightmap, int32 Mip, const TArray64<uint8>& Data)> Visit)
{
	TArray<ULandscapeComponent*> Components;
	if (const ULandscapeInfo* Info = Landscape.GetLandscapeInfo())
	{
		Info->ForEachLandscapeProxy([&Components](ALandscapeProxy* Proxy)
		{
			for (ULandscapeComponent* Component : Proxy->LandscapeComponents) if (Component) Components.Add(Component);
			return true;
		});
	}
	Components.Sort([](const ULandscapeComponent& A, const ULandscapeComponent& B)
	{
		const FIntPoint PA = A.GetSectionBase();
		const FIntPoint PB = B.GetSectionBase();
		return PA.Y != PB.Y ? PA.Y < PB.Y : PA.X < PB.X;
	});
	TSet<const UTexture2D*> Seen;
	TArray64<uint8> Data;
	for (ULandscapeComponent* Component : Components)
	{
		UTexture2D* Heightmap = Component->GetHeightmap(false);
		if (!Heightmap || Seen.Contains(Heightmap)) continue;
		Seen.Add(Heightmap);
		for (int32 Mip = 0; Mip < Heightmap->Source.GetNumMips(); Mip++) if (Heightmap->Source.GetMipData(Data, Mip)) Visit(*Heightmap, Mip, Data);
	}
}
#endif
}

#if WITH_EDITOR
namespace
{
// CSRoad.TerrainHash: what two runs (or two ways of merging) made of the ground, compared by a line of the log each.
void CSRoadTerrain_HashCommand(const TArray<FString>& Args, UWorld* World)
{
	if (!World && GEditor) World = GEditor->GetEditorWorldContext().World();
	if (!World) return;
	const FString Label = Args.Num() > 0 ? Args[0] : FString(TEXT("-"));
	for (ALandscape* Landscape : TActorRange<ALandscape>(World))
	{
		const bool bLanded = CSRoad::LandLandscapeEdits(*Landscape);
		FXxHash64Builder Hash;
		int32 Heightmaps = 0;
		int64 Bytes = 0;
		CSRoad::ForEachLandscapeHeightmap(*Landscape, [&Hash, &Heightmaps, &Bytes](const UTexture2D&, int32 Mip, const TArray64<uint8>& Data)
		{
			Heightmaps += Mip == 0 ? 1 : 0;
			Bytes += Data.Num();
			Hash.Update(Data.GetData(), uint64(Data.Num()));
		});
		UE_LOG(LogCSRoadNet, Log, TEXT("CSRoad.TerrainHash %s: %s %016llx over %d heightmaps, %lld bytes%s"), *Label, *Landscape->GetName(), Hash.Finalize().Hash, Heightmaps, Bytes,
			bLanded ? TEXT("") : TEXT(" (its edits had not landed)"));
	}
}

// Every component of the landscape, of all its proxies.
TArray<ULandscapeComponent*> CSRoadTerrain_Components(ALandscape& Landscape)
{
	TArray<ULandscapeComponent*> Components;
	if (const ULandscapeInfo* Info = Landscape.GetLandscapeInfo())
	{
		Info->ForEachLandscapeProxy([&Components](ALandscapeProxy* Proxy)
		{
			for (ULandscapeComponent* Component : Proxy->LandscapeComponents) if (Component) Components.Add(Component);
			return true;
		});
	}
	return Components;
}

// What a component's merge covers (world cm): its quads and one more all round, since a vertex's normal takes the heights of the vertices
// next to it.
FBox2D CSRoadTerrain_Area(const ULandscapeComponent& Component)
{
	const double Quads = Component.ComponentSizeQuads;
	const FBox Grown = FBox(FVector(-1.0, -1.0, 0.0), FVector(Quads + 1.0, Quads + 1.0, 0.0)).TransformBy(Component.GetComponentTransform());
	return FBox2D(FVector2D(Grown.Min), FVector2D(Grown.Max));
}

// The snapshot's terrain as CSCityLotsTerrain.ush reads it (LayoutGround), for points relative to Origin (world cm): its maps, the terrain's
// space from such a point and the world's z back from a terrain height. As CSCityLotsLayout_Place (CSCityLotsLayoutGpu.cpp) fills them for
// the plots: a parameter renamed there is renamed here as well. MaxDeparture: 4 m of the snapshot's, in world cm.
struct FCSRoadTerrain_Snapshot
{
	bool bDeparture = false;
	float MaxDeparture = 0.0f;
	FVector4f PlayableOffsetSize = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
	FVector4f WorldOffsetSize = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
	FIntVector4 Dims = FIntVector4(1, 1, 1, 1);
	FVector2f HeightScaleOffset = FVector2f::ZeroVector;
	FVector4f ToUnity = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f ToUnity2 = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
	FVector4f WorldZ = FVector4f(0.0f, 0.0f, 0.0f, 0.0f);
};

FCSRoadTerrain_Snapshot CSRoadTerrain_SnapshotOf(const CSRoad::FSavedTerrain* Terrain, const FTransform& NetworkToWorld, const FVector2D& Origin)
{
	FCSRoadTerrain_Snapshot Out;
	if (!Terrain || !Terrain->IsValid()) return Out;
	Out.bDeparture = true;
	Out.PlayableOffsetSize = FVector4f(Terrain->Playable.Offset.x, Terrain->Playable.Offset.y, Terrain->Playable.Size.x, Terrain->Playable.Size.y);
	Out.WorldOffsetSize = FVector4f(Terrain->World.Offset.x, Terrain->World.Offset.y, Terrain->World.Size.x, Terrain->World.Size.y);
	Out.Dims = FIntVector4(Terrain->Playable.Width, Terrain->Playable.Height, Terrain->World.Width, Terrain->World.Height);
	Out.HeightScaleOffset = FVector2f(Terrain->HeightScaleOffset.x, Terrain->HeightScaleOffset.y);
	const FVector L0 = NetworkToWorld.InverseTransformPosition(FVector(Origin, 0.0));
	const FVector Lx = NetworkToWorld.InverseTransformVector(FVector(1.0, 0.0, 0.0));
	const FVector Ly = NetworkToWorld.InverseTransformVector(FVector(0.0, 1.0, 0.0));
	// Unity x = local x / 100, Unity z = -local y / 100.
	Out.ToUnity = FVector4f(float(L0.X / 100.0), float(Lx.X / 100.0), float(Ly.X / 100.0), float(-L0.Y / 100.0));
	Out.ToUnity2 = FVector4f(float(-Lx.Y / 100.0), float(-Ly.Y / 100.0), 0.0f, 0.0f);
	// The world z over (local x, local y, a height of H metres): the transform's z row.
	const double Tz = NetworkToWorld.TransformPosition(FVector::ZeroVector).Z;
	const double Mx = NetworkToWorld.TransformVector(FVector(1.0, 0.0, 0.0)).Z;
	const double My = NetworkToWorld.TransformVector(FVector(0.0, 1.0, 0.0)).Z;
	const double Mz = NetworkToWorld.TransformVector(FVector(0.0, 0.0, 1.0)).Z;
	Out.WorldZ = FVector4f(float(Tz + Mx * L0.X + My * L0.Y), float(Mx * Lx.X + My * Lx.Y), float(Mx * Ly.X + My * Ly.Y), float(Mz * 100.0));
	Out.MaxDeparture = float(4.0 * FMath::Abs(Mz) * 100.0);
	return Out;
}
}

static FAutoConsoleCommandWithWorldAndArgs GCSRoadTerrainHashCommand(TEXT("CSRoad.TerrainHash"),
	TEXT("Logs a hash of each landscape's heightmaps (every mip, as merged and read back), once its edit layer updates have landed. Argument: a label for the line."),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&CSRoadTerrain_HashCommand));

class FCSRoadTerrainCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadTerrainCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadTerrainCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, Input)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, Output)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Ends)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Heights)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CellStart)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CellPieces)
		SHADER_PARAMETER(FVector3f, Origin)
		SHADER_PARAMETER(FVector3f, AxisX)
		SHADER_PARAMETER(FVector3f, AxisY)
		SHADER_PARAMETER(FVector2f, GridOrigin)
		SHADER_PARAMETER(float, CellSize)
		SHADER_PARAMETER(FIntPoint, GridSize)
		SHADER_PARAMETER(FIntPoint, Size)
		SHADER_PARAMETER(float, LandscapeZScale)
		SHADER_PARAMETER(float, LandscapeZOffset)
		SHADER_PARAMETER(float, Influence)
		SHADER_PARAMETER(float, HeightOffset)
		SHADER_PARAMETER(float, Shoulder)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadTerrainCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadTerrain.usf", "MainCS", SF_Compute);

// The road map's pass (CSRoadTerrain.usf, RoadMapCS): 2 UAVs (Output, TerrainStats).
class FCSRoadTerrainMapCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FCSRoadTerrainMapCS);
	SHADER_USE_PARAMETER_STRUCT(FCSRoadTerrainMapCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, Input)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, Output)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TerrainStats)
		SHADER_PARAMETER_STRUCT_INCLUDE(FCSRoadMapParameters, RoadMap)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTerrainPlayable)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, LayoutTerrainWorld)
		SHADER_PARAMETER(FVector4f, LayoutTerrainPlayableOffsetSize)
		SHADER_PARAMETER(FVector4f, LayoutTerrainWorldOffsetSize)
		SHADER_PARAMETER(FIntVector4, LayoutTerrainDims)
		SHADER_PARAMETER(FVector2f, LayoutTerrainHeightScaleOffset)
		SHADER_PARAMETER(FVector4f, LayoutToUnity)
		SHADER_PARAMETER(FVector4f, LayoutToUnity2)
		SHADER_PARAMETER(FVector4f, LayoutWorldZ)
		SHADER_PARAMETER(FIntPoint, Size)
		SHADER_PARAMETER(FIntPoint, VertexMin)
		SHADER_PARAMETER(FVector2f, QuadX)
		SHADER_PARAMETER(FVector2f, QuadY)
		SHADER_PARAMETER(float, LandscapeZScale)
		SHADER_PARAMETER(float, LandscapeZOffset)
		SHADER_PARAMETER(float, Influence)
		SHADER_PARAMETER(float, HeightOffset)
		SHADER_PARAMETER(float, Margin)
		SHADER_PARAMETER(float, Shoulder)
		SHADER_PARAMETER(uint32, bDeparture)
		SHADER_PARAMETER(float, MaxDeparture)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters) { return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5); }
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("CSROAD_TERRAIN_ROADMAP"), 1);
	}
};
IMPLEMENT_GLOBAL_SHADER(FCSRoadTerrainMapCS, "/Plugin/PCGPlugins/Shaders/Private/CSRoad/CSRoadTerrain.usf", "RoadMapCS", SF_Compute);

TArray<UE::Landscape::EditLayers::FEditLayerRendererState> UCSRoadTerrainLayer::GetEditLayerRendererStates(const UE::Landscape::EditLayers::FMergeContext* InMergeContext)
{
	TArray<UE::Landscape::EditLayers::FEditLayerRendererState> States;
	const ALandscape* Landscape = GetTypedOuter<ALandscape>();
	UWorld* World = Landscape ? Landscape->GetWorld() : nullptr;
	if (!World) return States;
	for (ACSRoadNetworkActor* Network : TActorRange<ACSRoadNetworkActor>(World))
	{
		UCSRoadTerrainRenderer* Renderer = Network->TerrainRendererOf(GetGuid());
		if (Renderer) States.Emplace(InMergeContext, TScriptInterface<ILandscapeEditLayerRenderer>(Renderer));
	}
	return States;
}
#endif

void UCSRoadTerrainRenderer::Set(const TSharedPtr<const CSRoad::FTerrainFootprint>& InFootprint, ALandscape* InLandscape, const FGuid& InLayerGuid, float InInfluence, float InHeightOffset)
{
#if WITH_EDITOR
	// A layer not drawn before (or drawn from the road map until now) and other settings change the ground under every piece, a shoulder of
	// another width every piece's reach: those merge every component.
	const bool bNewLayer = InLayerGuid != LayerGuid || bFollowing;
	const bool bWhole = bNewLayer || InInfluence != Influence || InHeightOffset != HeightOffset || (Footprint && InFootprint && Footprint->Shoulder != InFootprint->Shoulder);
	if (InLandscape && (bNewLayer || !Draws(InFootprint.Get(), InInfluence, InHeightOffset))) RequestMerge(*InLandscape, Footprint.Get(), InFootprint.Get(), bWhole);
#endif
	bFollowing = false;
	LayerGuid = InLayerGuid;
	Landscape = InLandscape;
	Influence = InInfluence;
	HeightOffset = InHeightOffset;
	if (Footprint == InFootprint) return;
	Footprint = InFootprint;
	Gpu = MakeShared<FGpu, ESPMode::ThreadSafe>();
	if (!Footprint || Footprint->Ends.Num() == 0) return;
	ENQUEUE_RENDER_COMMAND(CSRoadTerrainUpload)([Into = Gpu, From = Footprint](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadTerrainUpload"));
		auto Upload = [&GraphBuilder](const TCHAR* Name, uint32 Stride, const void* Data, int32 Num)
		{
			return GraphBuilder.ConvertToExternalBuffer(CreateStructuredBuffer(GraphBuilder, Name, Stride, uint32(Num), Data, uint64(Stride) * uint64(Num)));
		};
		Into->Ends = Upload(TEXT("CSRoadTerrain.Ends"), sizeof(FVector4f), From->Ends.GetData(), From->Ends.Num());
		Into->Heights = Upload(TEXT("CSRoadTerrain.Heights"), sizeof(FVector4f), From->Heights.GetData(), From->Heights.Num());
		Into->CellStart = Upload(TEXT("CSRoadTerrain.CellStart"), sizeof(uint32), From->CellStart.GetData(), From->CellStart.Num());
		Into->CellPieces = Upload(TEXT("CSRoadTerrain.CellPieces"), sizeof(uint32), From->CellPieces.GetData(), FMath::Max(From->CellPieces.Num(), 1));
		GraphBuilder.Execute();
	});
}

void UCSRoadTerrainRenderer::Follow(const TSharedPtr<CSRoad::FRoadMapGpu>& InMap, const TSharedPtr<const CSRoad::FSavedNetwork>& InSnapshot, const FTransform& InNetworkToWorld,
	const CSRoad::FTerrainLayerSettings& InSettings, ALandscape& InLandscape, const FGuid& InLayerGuid, bool bSettled)
{
#if WITH_EDITOR
	const double Now = FPlatformTime::Seconds();
	// From the footprint (Set), or as another layer: nothing it draws is known to be on the landscape.
	if (!bFollowing || InLayerGuid != LayerGuid)
	{
		bFollowing = true;
		Footprint.Reset();
		Gpu.Reset();
		bDrawn = false;
		Seen = 0;
		AskedSeen = 0;
		Settings = InSettings;
		Snapshot = InSnapshot;
		WantedSnapshot.Reset();
		WantedSince = 0.0;
		bPendingAll = false;
		Pending.Reset();
		AwaitingCollision.Reset();
		AwaitingBoxes.Reset();
	}
	LayerGuid = InLayerGuid;
	Landscape = &InLandscape;
	Map = InMap;
	NetworkToWorld = InNetworkToWorld;
	// Other settings or another snapshot: drawn (every component) once they have held a while, so that a slider dragged does not have every
	// component merged again each frame.
	auto SameSnapshot = [](const TSharedPtr<const CSRoad::FSavedNetwork>& A, const TSharedPtr<const CSRoad::FSavedNetwork>& B)
	{
		return A.Get() == B.Get() && (!A || A->Terrain.Serial == B->Terrain.Serial);
	};
	if (InSettings == Settings && SameSnapshot(InSnapshot, Snapshot)) WantedSince = 0.0;
	else if (WantedSince == 0.0 || !(InSettings == WantedSettings) || !SameSnapshot(InSnapshot, WantedSnapshot))
	{
		WantedSettings = InSettings;
		WantedSnapshot = InSnapshot;
		WantedSince = Now;
	}
	else if (Now - WantedSince >= CSRoadTerrain_SettleSeconds)
	{
		Settings = InSettings;
		Snapshot = InSnapshot;
		WantedSnapshot.Reset();
		WantedSince = 0.0;
		bPendingAll = true;
	}
	// The map's changes since what the asks took in: everything, or where records changed, widened by what a road reaches past its edge.
	if (!InMap)
	{
		if (Seen != 0) bPendingAll = true;
		Seen = 0;
	}
	else
	{
		const CSRoad::FRoadMapChanges Changes = InMap->ChangesSince(Seen);
		if (Changes.bAll) bPendingAll = true;
		else for (const FBox2D& Box : Changes.Boxes) CSRoad::AddTerrainBox(Pending, Box.ExpandBy(double(Settings.Margin) + double(Settings.Shoulder)));
		Seen = Changes.Serial;
	}

	const bool bIdle = InLandscape.IsUpToDate();
	// The last ask with collision has landed: where it changed the ground goes to whatever stands on it.
	if (bLanding && bIdle)
	{
		bLandedAll |= bLandingAll;
		for (const FBox2D& Box : Landing) CSRoad::AddTerrainBox(Landed, Box);
		Landing.Reset();
		bLanding = false;
		bLandingAll = false;
	}
	// One ask at a time: the next once the landscape has landed the last.
	if (!bIdle) return;
	if (!bDrawn)
	{
		// A layer not drawn before: every component at once, once there is a road to draw.
		if (InMap && InMap->NumRoads() > 0) AskWhole(InLandscape, TEXT("a layer not drawn before"));
		return;
	}
	if (bPendingAll)
	{
		// Everything waits for edits to settle, and takes what changed meanwhile along.
		if (bSettled) AskWhole(InLandscape, TEXT("every one: a build of everything, other settings or another snapshot"));
		return;
	}
	if (Pending.Num() > 0 && Now - LastAskSeconds >= double(CVarCSRoadTerrainMergeInterval.GetValueOnGameThread()) / 1000.0)
	{
		if (CVarCSRoadTerrainFullMerge.GetValueOnGameThread() != 0) AskWhole(InLandscape, TEXT("every one: CSRoad.TerrainFullMerge"));
		else AskComponents(InLandscape, Pending, bSettled || CVarCSRoadTerrainDeferCollision.GetValueOnGameThread() == 0);
		Pending.Reset();
		return;
	}
	// Edits settled: the collision of what merged without it.
	if (bSettled && AwaitingCollision.Num() > 0) AskCollision(InLandscape);
#endif
}

bool UCSRoadTerrainRenderer::IsTerrainUpToDate() const
{
#if WITH_EDITOR
	if (!bFollowing) return true;
	const TSharedPtr<CSRoad::FRoadMapGpu> Pinned = Map.Pin();
	const bool bTakenIn = Pinned ? Pinned->GetSerial() == Seen : Seen == 0;
	const bool bAsked = bDrawn || !(Pinned && Pinned->NumRoads() > 0);
	const ALandscape* Ground = Landscape.Get();
	return bTakenIn && bAsked && !bPendingAll && Pending.Num() == 0 && AwaitingCollision.Num() == 0 && !bLanding && WantedSince == 0.0 && (!Ground || Ground->IsUpToDate());
#else
	return true;
#endif
}

bool UCSRoadTerrainRenderer::TakeGroundChanges(TArray<FBox2D>& OutBoxes, bool& bOutAll)
{
	const bool bAny = bLandedAll || Landed.Num() > 0;
	bOutAll |= bLandedAll;
	for (const FBox2D& Box : Landed) CSRoad::AddTerrainBox(OutBoxes, Box);
	Landed.Reset();
	bLandedAll = false;
	return bAny;
}

bool UCSRoadTerrainRenderer::Draws(CSRoad::FRoadMapSerial InSerial, const CSRoad::FTerrainLayerSettings& InSettings) const
{
	return bFollowing && bDrawn && Seen == InSerial && Settings == InSettings && !bPendingAll && Pending.Num() == 0;
}

void UCSRoadTerrainRenderer::ResetAsksForTest()
{
	AskedForTest.Reset();
	bWholeAskedForTest = false;
}

int32 UCSRoadTerrainRenderer::ComponentsAskedForTest() const
{
	return AskedForTest.Num();
}

FUintVector2 UCSRoadTerrainRenderer::ReadStatsForTest() const
{
	FUintVector2 Out(0u, 0u);
	ENQUEUE_RENDER_COMMAND(CSRoadTerrainStatsForTest)([State = MapGpu, &Out](FRHICommandListImmediate& RHICmdList)
	{
		if (!State->Stats.IsValid()) return;
		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("CSRoadTerrain.StatsForTest"));
		const FRDGBufferRef Stats = GraphBuilder.RegisterExternalBuffer(State->Stats);
		FRHIGPUBufferReadback Back(TEXT("CSRoadTerrain.StatsReadback"));
		AddEnqueueCopyPass(GraphBuilder, &Back, Stats, 2u * sizeof(uint32));
		GraphBuilder.Execute();
		RHICmdList.SubmitAndBlockUntilGPUIdle();
		for (int32 Round = 0; Round < 1000 && !Back.IsReady(); Round++) FPlatformProcess::Sleep(0.001f);
		if (const uint32* Mapped = static_cast<const uint32*>(Back.Lock(2u * sizeof(uint32))))
		{
			Out = FUintVector2(Mapped[0], Mapped[1]);
			Back.Unlock();
		}
	});
	FlushRenderingCommands();
	return Out;
}

#if WITH_EDITOR
void UCSRoadTerrainRenderer::RequestMerge(ALandscape& InLandscape, const CSRoad::FTerrainFootprint* Before, const CSRoad::FTerrainFootprint* After, bool bWhole)
{
	TArray<ULandscapeComponent*> Components;
	if (const ULandscapeInfo* Info = InLandscape.GetLandscapeInfo())
	{
		Info->ForEachLandscapeProxy([&Components](ALandscapeProxy* Proxy)
		{
			for (ULandscapeComponent* Component : Proxy->LandscapeComponents) if (Component) Components.Add(Component);
			return true;
		});
	}
	LandscapeComponents = Components.Num();
	bWholeMerge = bWhole || CVarCSRoadTerrainFullMerge.GetValueOnGameThread() != 0;
	FString Why;
	if (bWholeMerge)
	{
		// Heights and weights of every component, with their collision, as a new layer's first merge.
		InLandscape.RequestLayersContentUpdateForceAll(ELandscapeLayerUpdateMode::Update_All);
		MergedComponents = LandscapeComponents;
		Why = bWhole ? TEXT("every one: a layer not drawn before, or other settings") : TEXT("every one: CSRoad.TerrainFullMerge");
	}
	else
	{
		TArray<FBox2D> Changed;
		CSRoad::ChangedTerrainReach(Before, After, Changed);
		FBox2D Union(ForceInit);
		for (const FBox2D& Box : Changed) Union += Box;
		MergedComponents = 0;
		for (ULandscapeComponent* Component : Components)
		{
			// Its quads and one more all round: a vertex's normal takes the heights of the vertices next to it.
			const double Quads = Component->ComponentSizeQuads;
			const FBox Grown = FBox(FVector(-1.0, -1.0, 0.0), FVector(Quads + 1.0, Quads + 1.0, 0.0)).TransformBy(Component->GetComponentTransform());
			const FBox2D Area(FVector2D(Grown.Min), FVector2D(Grown.Max));
			if (!Union.bIsValid || !Area.Intersect(Union) || !Changed.ContainsByPredicate([&Area](const FBox2D& Box) { return Area.Intersect(Box); })) continue;
			// Not bUpdateAll: it asks the whole landscape for Update_Heightmap_All, which turns the partial merge off (every
			// component merges again). The component's own flags come out as a whole merge sets them (collision and clients).
			Component->RequestHeightmapUpdate(false, true);
			MergedComponents++;
		}
		Why = FString::Printf(TEXT("%d pieces changed"), Changed.Num());
	}
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: terrain layer: %d of %d landscape components merged again (%s)"), *GetNameSafe(GetOuter()), MergedComponents, LandscapeComponents, *Why);
}

void UCSRoadTerrainRenderer::AskWhole(ALandscape& InLandscape, const TCHAR* Why)
{
	// Heights and weights of every component, with their collision and clients, as a new layer's first merge.
	InLandscape.RequestLayersContentUpdateForceAll(ELandscapeLayerUpdateMode::Update_All);
	LandscapeComponents = CSRoadTerrain_Components(InLandscape).Num();
	MergedComponents = LandscapeComponents;
	bWholeMerge = true;
	bDrawn = true;
	AskedSeen = Seen;
	bPendingAll = false;
	Pending.Reset();
	AwaitingCollision.Reset();
	AwaitingBoxes.Reset();
	Landing.Reset();
	bLanding = true;
	bLandingAll = true;
	Asks++;
	WholeAsks++;
	bWholeAskedForTest = true;
	LastAskSeconds = FPlatformTime::Seconds();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: terrain layer: %d of %d landscape components merged again (%s)"), *GetNameSafe(GetOuter()), MergedComponents, LandscapeComponents, Why);
}

void UCSRoadTerrainRenderer::AskComponents(ALandscape& InLandscape, const TArray<FBox2D>& Boxes, bool bCollision)
{
	const TArray<ULandscapeComponent*> Components = CSRoadTerrain_Components(InLandscape);
	LandscapeComponents = Components.Num();
	MergedComponents = 0;
	FBox2D Union(ForceInit);
	for (const FBox2D& Box : Boxes) Union += Box;
	for (ULandscapeComponent* Component : Components)
	{
		const FBox2D Area = CSRoadTerrain_Area(*Component);
		if (!Union.bIsValid || !Area.Intersect(Union) || !Boxes.ContainsByPredicate([&Area](const FBox2D& Box) { return Area.Intersect(Box); })) continue;
		// Not bUpdateAll: it asks the whole landscape for Update_Heightmap_All, which turns the partial merge off (every component merges
		// again). With collision, the component's own flags come out as a whole merge sets them (collision and clients); without, only its
		// bounds follow, and its collision is pending until an ask with it.
		Component->RequestHeightmapUpdate(false, bCollision);
		MergedComponents++;
		AskedForTest.Add(Component);
		if (!bCollision) AwaitingCollision.Add(Component);
	}
	bWholeMerge = false;
	Asks++;
	LastAskSeconds = FPlatformTime::Seconds();
	if (MergedComponents > 0)
	{
		if (bCollision)
		{
			for (const FBox2D& Box : Boxes) CSRoad::AddTerrainBox(Landing, Box);
			bLanding = true;
		}
		else for (const FBox2D& Box : Boxes) CSRoad::AddTerrainBox(AwaitingBoxes, Box);
	}
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: terrain layer: %d of %d landscape components merged again (road map %u -> %u, %d boxes%s)"), *GetNameSafe(GetOuter()), MergedComponents,
		LandscapeComponents, uint32(AskedSeen & 0xFFFFFFFFull), uint32(Seen & 0xFFFFFFFFull), Boxes.Num(), bCollision ? TEXT("") : TEXT(", collision once edits settle"));
	AskedSeen = Seen;
}

void UCSRoadTerrainRenderer::AskCollision(ALandscape& InLandscape)
{
	int32 Asked = 0;
	for (const TWeakObjectPtr<ULandscapeComponent>& Weak : AwaitingCollision)
	{
		ULandscapeComponent* Component = Weak.Get();
		if (!Component) continue;
		// Merged again with its collision (pending since its merges without it) and clients.
		Component->RequestHeightmapUpdate(false, true);
		AskedForTest.Add(Component);
		Asked++;
	}
	LandscapeComponents = CSRoadTerrain_Components(InLandscape).Num();
	MergedComponents = Asked;
	bWholeMerge = false;
	Asks++;
	LastAskSeconds = FPlatformTime::Seconds();
	if (Asked > 0)
	{
		for (const FBox2D& Box : AwaitingBoxes) CSRoad::AddTerrainBox(Landing, Box);
		bLanding = true;
	}
	AwaitingCollision.Reset();
	AwaitingBoxes.Reset();
	UE_LOG(LogCSRoadNet, Log, TEXT("%s: terrain layer: %d of %d landscape components merged again (their collision, edits settled)"), *GetNameSafe(GetOuter()), MergedComponents,
		LandscapeComponents);
}

void UCSRoadTerrainRenderer::GetRendererStateInfo(const UE::Landscape::EditLayers::FMergeContext* InMergeContext, UE::Landscape::EditLayers::FEditLayerTargetTypeState& OutSupportedTargetTypeState,
	UE::Landscape::EditLayers::FEditLayerTargetTypeState& OutEnabledTargetTypeState, TArray<UE::Landscape::EditLayers::FTargetLayerGroup>& OutTargetLayerGroups) const
{
	OutSupportedTargetTypeState.AddTargetTypeMask(ELandscapeToolTargetTypeFlags::Heightmap);
	if (bFollowing)
	{
		// Following the map: drawn while it holds a road (none: the ground under the layer as it is).
		const TSharedPtr<CSRoad::FRoadMapGpu> Pinned = Map.Pin();
		if (Pinned && Pinned->NumRoads() > 0) OutEnabledTargetTypeState.AddTargetTypeMask(ELandscapeToolTargetTypeFlags::Heightmap);
		return;
	}
	if (Footprint && Footprint->Ends.Num() > 0) OutEnabledTargetTypeState.AddTargetTypeMask(ELandscapeToolTargetTypeFlags::Heightmap);
}

TArray<UE::Landscape::EditLayers::FEditLayerRenderItem> UCSRoadTerrainRenderer::GetRenderItems(const UE::Landscape::EditLayers::FMergeContext* InMergeContext) const
{
	using namespace UE::Landscape::EditLayers;
	// Each texel reads only the heights merged so far at its own place.
	const FEditLayerTargetTypeState Enabled(InMergeContext, ELandscapeToolTargetTypeFlags::Heightmap);
	return { FEditLayerRenderItem(Enabled, FInputWorldArea::CreateLocalComponent(), FOutputWorldArea::CreateLocalComponent(), false) };
}

UE::Landscape::EditLayers::ERenderFlags UCSRoadTerrainRenderer::GetRenderFlags(const UE::Landscape::EditLayers::FMergeContext* InMergeContext) const
{
	return UE::Landscape::EditLayers::ERenderFlags::RenderMode_Immediate;
}

bool UCSRoadTerrainRenderer::RenderLayer(UE::Landscape::EditLayers::FRenderParams& RenderParams, UE::Landscape::FRDGBuilderRecorder& RDGBuilderRecorder)
{
	if (bFollowing) return RenderRoadMap(RenderParams, RDGBuilderRecorder);
	if (!RenderParams.MergeRenderContext->IsHeightmapMerge() || !Footprint || Footprint->Ends.Num() == 0 || !Gpu) return false;
	RenderParams.MergeRenderContext->CycleBlendRenderTargets(RDGBuilderRecorder);
	ULandscapeScratchRenderTarget* WriteRT = RenderParams.MergeRenderContext->GetBlendRenderTargetWrite();
	ULandscapeScratchRenderTarget* ReadRT = RenderParams.MergeRenderContext->GetBlendRenderTargetRead();
	WriteRT->TransitionTo(ERHIAccess::RTV, RDGBuilderRecorder);
	ReadRT->TransitionTo(ERHIAccess::SRVMask, RDGBuilderRecorder);
	FTextureRenderTargetResource* Read = ReadRT->GetRenderTarget2D()->GameThread_GetRenderTargetResource();
	FTextureRenderTargetResource* Write = WriteRT->GetRenderTarget2D()->GameThread_GetRenderTargetResource();
	if (!Read || !Write) return false;

	// A texel of the render area is a landscape vertex: the area's transform takes (x, y) to it.
	const FTransform& Area = RenderParams.RenderAreaWorldTransform;
	const FIntPoint Size = RenderParams.RenderAreaSectionRect.Size();
	const FVector3f Origin(Area.TransformPosition(FVector::ZeroVector));
	const FVector3f AxisX(Area.TransformVector(FVector::ForwardVector));
	const FVector3f AxisY(Area.TransformVector(FVector::RightVector));
	const ALandscape* Ground = Landscape.Get();
	const float ZScale = Ground ? float(Ground->GetActorScale3D().Z) : 1.0f;
	const float ZOffset = Ground ? float(Ground->GetActorLocation().Z) : 0.0f;
	const TSharedPtr<const CSRoad::FTerrainFootprint> Drawn = Footprint;
	const TSharedPtr<FGpu, ESPMode::ThreadSafe> Buffers = Gpu;
	const float CapturedInfluence = FMath::Clamp(Influence, 0.0f, 1.0f);
	const float CapturedOffset = HeightOffset;
	auto Command = [=](FRDGBuilder& GraphBuilder)
	{
		if (!Buffers->Ends) return;
		FRDGTextureRef Input = RegisterExternalTexture(GraphBuilder, Read->GetRenderTargetTexture(), TEXT("CSRoadTerrain.Input"));
		FRDGTextureRef Blended = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("CSRoadTerrain.Blended"));
		FCSRoadTerrainCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadTerrainCS::FParameters>();
		Parameters->Input = Input;
		Parameters->Output = GraphBuilder.CreateUAV(Blended);
		Parameters->Ends = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Buffers->Ends));
		Parameters->Heights = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Buffers->Heights));
		Parameters->CellStart = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Buffers->CellStart));
		Parameters->CellPieces = GraphBuilder.CreateSRV(GraphBuilder.RegisterExternalBuffer(Buffers->CellPieces));
		Parameters->Origin = Origin;
		Parameters->AxisX = AxisX;
		Parameters->AxisY = AxisY;
		Parameters->GridOrigin = Drawn->GridOrigin;
		Parameters->CellSize = Drawn->CellSize;
		Parameters->GridSize = Drawn->GridSize;
		Parameters->Size = Size;
		Parameters->LandscapeZScale = ZScale;
		Parameters->LandscapeZOffset = ZOffset;
		Parameters->Influence = CapturedInfluence;
		Parameters->HeightOffset = CapturedOffset;
		Parameters->Shoulder = Drawn->Shoulder;
		TShaderMapRef<FCSRoadTerrainCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadTerrain"), Shader, Parameters, FComputeShaderUtils::GetGroupCount(Size, 8));
		FRDGTextureRef Output = RegisterExternalTexture(GraphBuilder, Write->GetRenderTargetTexture(), TEXT("CSRoadTerrain.Output"));
		FRDGDrawTextureInfo DrawInfo;
		DrawInfo.Size = Size;
		AddDrawTexturePass(GraphBuilder, GetGlobalShaderMap(GMaxRHIFeatureLevel), Blended, Output, DrawInfo);
	};
	using FExternalAccess = UE::Landscape::FRDGBuilderRecorder::FRDGExternalTextureAccessFinal;
	const TArray<FExternalAccess> Accesses = { { Read, ERHIAccess::SRVMask }, { Write, ERHIAccess::RTV } };
	RDGBuilderRecorder.EnqueueRDGCommand(MoveTemp(Command), Accesses);
	return true;
}

bool UCSRoadTerrainRenderer::RenderRoadMap(UE::Landscape::EditLayers::FRenderParams& RenderParams, UE::Landscape::FRDGBuilderRecorder& RDGBuilderRecorder)
{
	const TSharedPtr<CSRoad::FRoadMapGpu> Pinned = Map.Pin();
	const ALandscape* Merged = RenderParams.MergeRenderContext->GetLandscape();
	if (!RenderParams.MergeRenderContext->IsHeightmapMerge() || !Pinned || Pinned->NumRoads() == 0 || !Merged) return false;
	// A texel of the render area is a landscape vertex (RenderAreaSectionRect.Min and on), placed by the landscape's own transform: the same
	// float for a vertex whatever batch it is merged in (the file's head).
	const FIntPoint Size = RenderParams.RenderAreaSectionRect.Size();
	const FIntVector Groups = FComputeShaderUtils::GetGroupCount(Size, 8);
	if (Size.X <= 0 || Size.Y <= 0 || Groups.X > 65535 || Groups.Y > 65535)
	{
		UE_LOG(LogCSRoadNet, Error, TEXT("%s: terrain layer: a render area of %d x %d texels is past what a dispatch takes; left as it is"), *GetNameSafe(GetOuter()), Size.X, Size.Y);
		return false;
	}
	RenderParams.MergeRenderContext->CycleBlendRenderTargets(RDGBuilderRecorder);
	ULandscapeScratchRenderTarget* WriteRT = RenderParams.MergeRenderContext->GetBlendRenderTargetWrite();
	ULandscapeScratchRenderTarget* ReadRT = RenderParams.MergeRenderContext->GetBlendRenderTargetRead();
	WriteRT->TransitionTo(ERHIAccess::RTV, RDGBuilderRecorder);
	ReadRT->TransitionTo(ERHIAccess::SRVMask, RDGBuilderRecorder);
	FTextureRenderTargetResource* Read = ReadRT->GetRenderTarget2D()->GameThread_GetRenderTargetResource();
	FTextureRenderTargetResource* Write = WriteRT->GetRenderTarget2D()->GameThread_GetRenderTargetResource();
	if (!Read || !Write) return false;

	const FTransform& LandscapeToWorld = Merged->GetTransform();
	const FIntPoint VertexMin = RenderParams.RenderAreaSectionRect.Min;
	const FVector2D Origin(LandscapeToWorld.GetTranslation());
	const FVector2f QuadX(FVector2D(LandscapeToWorld.TransformVector(FVector::ForwardVector)));
	const FVector2f QuadY(FVector2D(LandscapeToWorld.TransformVector(FVector::RightVector)));
	const float ZScale = float(Merged->GetActorScale3D().Z);
	const float ZOffset = float(Merged->GetActorLocation().Z);
	const CSRoad::FTerrainLayerSettings Drawn = Settings;
	const float CapturedInfluence = FMath::Clamp(Drawn.Influence, 0.0f, 1.0f);
	const float Margin = FMath::Clamp(Drawn.Margin, 0.0f, CSRoad::TerrainMaxReach);
	const float Shoulder = FMath::Clamp(Drawn.Shoulder, 0.0f, CSRoad::TerrainMaxReach - Margin);
	// The snapshot is kept until the graph has run: its maps go up as they are (CSRoad::GpuTerrainMap).
	const TSharedPtr<const CSRoad::FSavedNetwork> Kept = Snapshot && Snapshot->Terrain.IsValid() ? Snapshot : nullptr;
	const FCSRoadTerrain_Snapshot Place = CSRoadTerrain_SnapshotOf(Kept ? &Kept->Terrain : nullptr, NetworkToWorld, Origin);
	const TSharedRef<CSRoad::FRoadMapGpuData> MapData = Pinned->GetData();
	const TSharedRef<FMapGpu, ESPMode::ThreadSafe> State = MapGpu;
	auto Command = [=](FRDGBuilder& GraphBuilder)
	{
		FRDGTextureRef Input = RegisterExternalTexture(GraphBuilder, Read->GetRenderTargetTexture(), TEXT("CSRoadTerrain.Input"));
		FRDGTextureRef Blended = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV), TEXT("CSRoadTerrain.Blended"));
		// The counters, zero the first time.
		if (!State->Stats.IsValid())
		{
			const FRDGBufferRef Made = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), 2), TEXT("CSRoadTerrain.Stats"));
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(Made), 0u);
			State->Stats = GraphBuilder.ConvertToExternalBuffer(Made);
		}
		FCSRoadTerrainMapCS::FParameters* Parameters = GraphBuilder.AllocParameters<FCSRoadTerrainMapCS::FParameters>();
		Parameters->Input = Input;
		Parameters->Output = GraphBuilder.CreateUAV(Blended);
		Parameters->TerrainStats = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(State->Stats));
		CSRoad::SetRoadMapParameters(GraphBuilder, &MapData.Get(), Origin, Parameters->RoadMap);
		const CSRoad::FSavedTerrain* Terrain = Kept ? &Kept->Terrain : nullptr;
		Parameters->LayoutTerrainPlayable = CSRoad::GpuTerrainMap(GraphBuilder, Terrain, 0);
		Parameters->LayoutTerrainWorld = CSRoad::GpuTerrainMap(GraphBuilder, Terrain, 1);
		Parameters->LayoutTerrainPlayableOffsetSize = Place.PlayableOffsetSize;
		Parameters->LayoutTerrainWorldOffsetSize = Place.WorldOffsetSize;
		Parameters->LayoutTerrainDims = Place.Dims;
		Parameters->LayoutTerrainHeightScaleOffset = Place.HeightScaleOffset;
		Parameters->LayoutToUnity = Place.ToUnity;
		Parameters->LayoutToUnity2 = Place.ToUnity2;
		Parameters->LayoutWorldZ = Place.WorldZ;
		Parameters->Size = Size;
		Parameters->VertexMin = VertexMin;
		Parameters->QuadX = QuadX;
		Parameters->QuadY = QuadY;
		Parameters->LandscapeZScale = ZScale;
		Parameters->LandscapeZOffset = ZOffset;
		Parameters->Influence = CapturedInfluence;
		Parameters->HeightOffset = Drawn.HeightOffset;
		Parameters->Margin = Margin;
		Parameters->Shoulder = Shoulder;
		Parameters->bDeparture = Place.bDeparture ? 1u : 0u;
		Parameters->MaxDeparture = Place.MaxDeparture;
		TShaderMapRef<FCSRoadTerrainMapCS> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("CSRoadTerrain (road map)"), Shader, Parameters, Groups);
		FRDGTextureRef Output = RegisterExternalTexture(GraphBuilder, Write->GetRenderTargetTexture(), TEXT("CSRoadTerrain.Output"));
		FRDGDrawTextureInfo DrawInfo;
		DrawInfo.Size = Size;
		AddDrawTexturePass(GraphBuilder, GetGlobalShaderMap(GMaxRHIFeatureLevel), Blended, Output, DrawInfo);
	};
	using FExternalAccess = UE::Landscape::FRDGBuilderRecorder::FRDGExternalTextureAccessFinal;
	const TArray<FExternalAccess> Accesses = { { Read, ERHIAccess::SRVMask }, { Write, ERHIAccess::RTV } };
	RDGBuilderRecorder.EnqueueRDGCommand(MoveTemp(Command), Accesses);
	return true;
}
#endif
