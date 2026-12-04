// Shared by the terrain layer's tests (CSRoadTerrainLayerTests.cpp, CSRoadTerrainMapTests.cpp): landscapes made for them, their heightmaps
// as merged and read back (whole, or vertex by vertex), byte for byte comparisons, the network ticked as the editor's frames would, and the
// road map's content compared whatever slots it gave the roads.
#pragma once

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CSRoadMapGpu.h"
#include "CSRoadNetworkActor.h"
#include "CSRoadTerrainLayer.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "Hash/xxhash.h"
#include "Landscape.h"
#include "LandscapeComponent.h"
#include "LandscapeInfo.h"
#include "Misc/AutomationTest.h"
#include "RenderingThread.h"

namespace CSRoadTerrainTests
{
// Every mip of every heightmap of a landscape, as merged and read back.
struct FHeights
{
	TArray<FString> Names;
	TArray<TArray64<uint8>> Mips;
};

inline FHeights Read(ALandscape& Landscape)
{
	FHeights Out;
	CSRoad::ForEachLandscapeHeightmap(Landscape, [&Out](const UTexture2D& Heightmap, int32 Mip, const TArray64<uint8>& Data)
	{
		Out.Names.Add(FString::Printf(TEXT("%s mip %d"), *Heightmap.GetName(), Mip));
		Out.Mips.Add(Data);
	});
	return Out;
}

// Empty when the two are the same byte for byte; else how many bytes differ, in how many mips, and where the first does.
inline FString Diff(const FHeights& A, const FHeights& B)
{
	if (A.Mips.Num() != B.Mips.Num()) return FString::Printf(TEXT("%d mips against %d"), A.Mips.Num(), B.Mips.Num());
	int64 Bytes = 0;
	int32 Mips = 0;
	FString First;
	for (int32 M = 0; M < A.Mips.Num(); M++)
	{
		const TArray64<uint8>& X = A.Mips[M];
		const TArray64<uint8>& Y = B.Mips[M];
		if (X.Num() != Y.Num()) return FString::Printf(TEXT("%s: %lld bytes against %lld"), *A.Names[M], X.Num(), Y.Num());
		if (FMemory::Memcmp(X.GetData(), Y.GetData(), X.Num()) == 0) continue;
		Mips++;
		for (int64 K = 0; K < X.Num(); K++)
		{
			if (X[K] == Y[K]) continue;
			if (First.IsEmpty()) First = FString::Printf(TEXT("%s byte %lld (%d against %d)"), *A.Names[M], K, int32(X[K]), int32(Y[K]));
			Bytes++;
		}
	}
	return Mips == 0 ? FString() : FString::Printf(TEXT("%lld bytes in %d mips differ, the first at %s"), Bytes, Mips, *First);
}

// A landscape of Components x Components components, 2 x 2 sections of SectionQuads quads, 1 m a quad (128 height units a metre, 32768 at
// z 0), centred on the origin, vertex (X, Y) at Height(X, Y); its import landed. Null (a failed test) when it could not be made.
inline ALandscape* MakeLandscape(FAutomationTestBase& Test, UWorld* World, int32 Components, int32 SectionQuads, TFunctionRef<uint16(int32 X, int32 Y)> Height)
{
	const int32 Size = Components * 2 * SectionQuads + 1;
	TArray<uint16> Heights;
	Heights.SetNumUninitialized(Size * Size);
	for (int32 Y = 0; Y < Size; Y++) for (int32 X = 0; X < Size; X++) Heights[Y * Size + X] = Height(X, Y);
	const double Half = (Size - 1) * 50.0;
	ALandscape* Landscape = World->SpawnActor<ALandscape>(ALandscape::StaticClass(), FTransform(FVector(-Half, -Half, 0.0)));
	if (!Test.TestNotNull(TEXT("landscape"), Landscape)) return nullptr;
	Landscape->SetActorRelativeScale3D(FVector(100.0));
	TMap<FGuid, TArray<uint16>> HeightData;
	HeightData.Add(FGuid(), MoveTemp(Heights));
	TMap<FGuid, TArray<FLandscapeImportLayerInfo>> LayerData;
	LayerData.Add(FGuid());
	Landscape->Import(FGuid::NewGuid(), 0, 0, Size - 1, Size - 1, 2, SectionQuads, HeightData, TEXT(""), LayerData, ELandscapeImportAlphamapType::Additive, TArrayView<const FLandscapeLayer>());
	if (ULandscapeInfo* Info = Landscape->GetLandscapeInfo()) Info->UpdateLayerInfoMap(Landscape);
	Test.TestEqual(TEXT("landscape: components"), Landscape->LandscapeComponents.Num(), Components * Components);
	Test.TestTrue(TEXT("landscape: imported and landed"), CSRoad::LandLandscapeEdits(*Landscape));
	return Landscape;
}

// The final height (as merged and read back) of each vertex of a landscape made by MakeLandscape, row by row: Side x Side.
inline TArray<uint16> VertexHeights(ALandscape& Landscape, int32& OutSide)
{
	TArray<uint16> Out;
	OutSide = 0;
	const ULandscapeInfo* Info = Landscape.GetLandscapeInfo();
	if (!Info) return Out;
	const int32 ComponentQuads = Info->ComponentSizeQuads;
	const int32 SubQuads = Info->SubsectionSizeQuads;
	const int32 Subs = Info->ComponentNumSubsections;
	FIntPoint Most(0, 0);
	for (const TPair<FIntPoint, ULandscapeComponent*>& Pair : Info->XYtoComponentMap) Most = Most.ComponentMax(Pair.Key);
	OutSide = (Most.X + 1) * ComponentQuads + 1;
	Out.SetNumZeroed(OutSide * OutSide);
	TMap<const UTexture2D*, TArray64<uint8>> Sources;
	for (const TPair<FIntPoint, ULandscapeComponent*>& Pair : Info->XYtoComponentMap)
	{
		const ULandscapeComponent* Component = Pair.Value;
		UTexture2D* Heightmap = Component ? Component->GetHeightmap(false) : nullptr;
		if (!Heightmap) continue;
		TArray64<uint8>* Data = Sources.Find(Heightmap);
		if (!Data)
		{
			Data = &Sources.Add(Heightmap);
			Heightmap->Source.GetMipData(*Data, 0);
		}
		const int32 SizeU = Heightmap->Source.GetSizeX();
		const int32 SizeV = Heightmap->Source.GetSizeY();
		const int32 OffsetX = static_cast<int32>(Component->HeightmapScaleBias.Z * SizeU);
		const int32 OffsetY = static_cast<int32>(Component->HeightmapScaleBias.W * SizeV);
		// As FLandscapeEditDataInterface reads it: each subsection's vertices, their texels side by side (a border vertex twice).
		for (int32 SubY = 0; SubY < Subs; SubY++) for (int32 SubX = 0; SubX < Subs; SubX++) for (int32 V = 0; V <= SubQuads; V++) for (int32 U = 0; U <= SubQuads; U++)
		{
			const int32 X = Pair.Key.X * ComponentQuads + SubX * SubQuads + U;
			const int32 Y = Pair.Key.Y * ComponentQuads + SubY * SubQuads + V;
			const int64 Texel = int64(OffsetX + (SubQuads + 1) * SubX + U) + int64(OffsetY + (SubQuads + 1) * SubY + V) * SizeU;
			if (X >= OutSide || Y >= OutSide || (Texel + 1) * 4 > Data->Num()) continue;
			// FColor: B, G, R, A; the height R high, G low.
			const uint8* Color = Data->GetData() + Texel * 4;
			Out[Y * OutSide + X] = uint16((uint16(Color[2]) << 8) | uint16(Color[1]));
		}
	}
	return Out;
}

// The world place (cm) of a landscape vertex.
inline FVector2D VertexAt(const ALandscape& Landscape, int32 X, int32 Y)
{
	return FVector2D(Landscape.GetTransform().TransformPosition(FVector(X, Y, 0.0)));
}

// The landscape vertex at a world place (cm), rounded.
inline FIntPoint VertexOf(const ALandscape& Landscape, double WorldX, double WorldY)
{
	const FVector Local = Landscape.GetTransform().InverseTransformPosition(FVector(WorldX, WorldY, 0.0));
	return FIntPoint(FMath::RoundToInt32(Local.X), FMath::RoundToInt32(Local.Y));
}

// A vertex's height as the layer leaves it: Current blended towards a world height (cm, the offset added) by Coverage, as RoadMapCS does.
inline int32 Pressed(const ALandscape& Landscape, int32 Current, double HeightCm, double HeightOffset, double Coverage)
{
	const float ZScale = float(Landscape.GetActorScale3D().Z);
	const float ZOffset = float(Landscape.GetActorLocation().Z);
	const float Target = (float(HeightCm) + float(HeightOffset) - ZOffset) / FMath::Max(ZScale, 1e-4f) * 128.0f + 32768.0f;
	const float Blended = Coverage > 0.0 ? FMath::Lerp(float(Current), Target, float(Coverage)) : float(Current);
	return FMath::Clamp(FMath::RoundToInt32(Blended), 0, 65535);
}

// RoadMapCS's shoulder: how much of the way a vertex D (cm) past a road's outer edge goes to it.
inline double ShoulderCoverage(double D, double Margin, double Shoulder)
{
	if (D <= Margin) return 1.0;
	return 1.0 - FMath::SmoothStep(Margin, Margin + FMath::Max(Shoulder, 1e-3), D);
}

// Ticks the network as the editor's frames would, the landscape's edit layers updated in between (the editor's own tick does that), until for
// a few frames it has nothing to build or make and its terrain layer nothing to ask or land; then lands the landscape's last merges.
inline bool Settle(ACSRoadNetworkActor& Network, ALandscape& Landscape, int32 MaxFrames = 4000)
{
	int32 Quiet = 0;
	for (int32 Frame = 0; Frame < MaxFrames && Quiet < 3; Frame++)
	{
		Network.Tick(0.0f);
		FlushRenderingCommands();
		if (!Landscape.IsUpToDate()) Landscape.ForceUpdateLayersContent();
		const bool bBusy = Network.IsBuilding() || Network.IsUpdatePending() || Network.IsPreviewPending() || Network.IsTerrainPending();
		Quiet = bBusy ? 0 : Quiet + 1;
		FPlatformProcess::Sleep(0.002f);
	}
	const bool bLanded = CSRoad::LandLandscapeEdits(Landscape);
	return bLanded && Quiet >= 3;
}

// The terrain layer's renderer of a network (null: none yet).
inline UCSRoadTerrainRenderer* RendererOf(const ACSRoadNetworkActor& Network, ALandscape& Landscape)
{
	UCSRoadTerrainRenderer* Renderer = nullptr;
	for (const FLandscapeLayer& Layer : Landscape.GetLayersConst()) if (Layer.EditLayer && Layer.EditLayer->IsA<UCSRoadTerrainLayer>() && !Renderer) Renderer = Network.TerrainRendererOf(Layer.EditLayer->GetGuid());
	return Renderer;
}

// The road map's content whatever slots it gave the roads: each valid road's key, flags, prefab, its nodes' keys and the rest of its record,
// in the order of the keys (the mirror caught up first).
inline uint64 MapHash(const CSRoad::FRoadMapGpu& Map)
{
	Map.CatchUpMirror();
	const CSRoad::FRoadMapMirror& Mirror = Map.GetMirror();
	TArray<TPair<uint64, uint32>> Keys;
	for (uint32 Slot = 0; Slot < Mirror.RoadSlots; Slot++) if ((Mirror.RoadFlags(Slot) & CSRoad::RoadMapFlag::Valid) != 0u) Keys.Add(TPair<uint64, uint32>(Mirror.RoadKeys[int32(Slot)], Slot));
	Keys.Sort([](const TPair<uint64, uint32>& A, const TPair<uint64, uint32>& B) { return A.Key < B.Key; });
	FXxHash64Builder Hash;
	for (const TPair<uint64, uint32>& Key : Keys)
	{
		const uint32 Slot = Key.Value;
		const FVector4f* Record = Mirror.Roads.GetData() + int64(Slot) * CSRoad::RoadMapRoadStride;
		Hash.Update(&Key.Key, sizeof(uint64));
		// Row 0: the flags and the prefab as they are, the nodes by their keys (their slots may differ).
		Hash.Update(&Record[0].X, sizeof(float));
		Hash.Update(&Record[0].W, sizeof(float));
		for (const bool bEnd : { false, true })
		{
			const uint32 Node = Mirror.RoadNode(Slot, bEnd);
			const uint64 NodeKey = Node < Mirror.NodeSlots ? Mirror.NodeKeys[int32(Node)] : 0u;
			Hash.Update(&NodeKey, sizeof(uint64));
		}
		Hash.Update(Record + 1, (CSRoad::RoadMapRoadStride - 1) * sizeof(FVector4f));
	}
	return Hash.Finalize().Hash;
}
}

#endif
