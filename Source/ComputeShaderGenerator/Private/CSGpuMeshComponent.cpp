#include "CSGpuMeshComponent.h"
#include "CSStaticMeshAssetSink.h"

// GetDefaultSurfaceMaterial 的 MD_Surface（EMaterialDomain）。unity 构建里靠邻居 TU 兜住，
// -SingleFile 才炸 —— 与坑表里"unity 构建掩盖缺失 include"记的是同一件事，与本轮改动无关。
#include "MaterialDomain.h"

UCSGpuMeshComponent::UCSGpuMeshComponent()
{
	PrimaryComponentTick.bCanEverTick = false;
	SetCollisionEnabled(ECollisionEnabled::NoCollision);
}

FBoxSphereBounds UCSGpuMeshComponent::CalcBounds(const FTransform& LocalToWorld) const
{
	const FBox Box = LocalBounds.IsValid ? LocalBounds : FBox(FVector(-100.0), FVector(100.0));
	return FBoxSphereBounds(Box.TransformBy(LocalToWorld));
}

void UCSGpuMeshComponent::GetUsedMaterials(TArray<UMaterialInterface*>& OutMaterials, bool bGetDebugMaterials) const
{
	if (UMaterialInterface* Mat = GetRenderMaterial()) OutMaterials.Add(Mat);
}

// -----------------------------------------------------------------------------
// GPU 快照 -> StaticMesh（原 CSGpuMeshConvert.cpp，2026-08 并入本 TU）
// -----------------------------------------------------------------------------

#include "Engine/StaticMesh.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "Materials/Material.h"
#include "Materials/MaterialInterface.h"
#include "Async/ParallelFor.h"

#if WITH_EDITOR

#include "CSGpuMeshComponent.h"
#include "GameFramework/Actor.h"
#include "Engine/Level.h"
#include "UObject/Package.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetUtils/CreateStaticMeshUtil.h"
#include "EditorAssetLibrary.h"
#include "Misc/PackageName.h"
#include "PackageTools.h"

#endif

namespace
{
bool IsFiniteVec(const FVector& V)
{
	return !V.ContainsNaN() && FMath::IsFinite(V.X) && FMath::IsFinite(V.Y) && FMath::IsFinite(V.Z);
}

#if WITH_EDITOR
// Default save location when the caller passes an empty path: an "AutoResult" folder sitting next to
// the component's current level asset — e.g. level /Game/Maps/L_Foo -> /Game/Maps/AutoResult/SM_<owner>.
// Returns an empty string when the owning level can't be resolved to a content path (e.g. an
// unsaved /Temp map), in which case the caller must supply an explicit path.
FString BuildDefaultResultAssetPath(const AActor* Owner, const FString& NameSuffix = FString())
{
	const ULevel* Level = Owner ? Owner->GetLevel() : nullptr;
	const UPackage* LevelPackage = Level ? Level->GetPackage() : nullptr;
	const FString LevelPackageName = LevelPackage ? LevelPackage->GetName() : FString();
	if (!FPackageName::IsValidLongPackageName(LevelPackageName)) return FString();

	const FString LevelFolder = FPackageName::GetLongPackagePath(LevelPackageName); // e.g. /Game/Maps
	if (LevelFolder.IsEmpty()) return FString();

	FString BaseName = Owner->GetName();
	if (BaseName.IsEmpty()) BaseName = TEXT("GpuMesh");
	return FString::Printf(TEXT("%s/AutoResult/SM_%s%s"), *LevelFolder, *BaseName, *NameSuffix);
}
#endif
}

bool UCSGpuMeshComponent::BuildGpuMeshDescription(
	const FCSGpuMeshCPUData& MeshData,
	const FTransform& ActorTransform,
	bool bConvertToActorLocalSpace,
	FMeshDescription& OutMeshDescription)
{
	OutMeshDescription.Empty();
	if (!MeshData.IsValid()) return false;

	FStaticMeshAttributes Attributes(OutMeshDescription);
	Attributes.Register();
	TVertexAttributesRef<FVector3f> VertexPositions = Attributes.GetVertexPositions();
	TPolygonGroupAttributesRef<FName> PolygonGroupMaterialSlotNames = Attributes.GetPolygonGroupMaterialSlotNames();
	TVertexInstanceAttributesRef<FVector3f> VertexInstanceNormals = Attributes.GetVertexInstanceNormals();
	TVertexInstanceAttributesRef<FVector3f> VertexInstanceTangents = Attributes.GetVertexInstanceTangents();
	TVertexInstanceAttributesRef<float> VertexInstanceBinormalSigns = Attributes.GetVertexInstanceBinormalSigns();
	TVertexInstanceAttributesRef<FVector4f> VertexInstanceColors = Attributes.GetVertexInstanceColors();
	TVertexInstanceAttributesRef<FVector2f> VertexInstanceUVs = Attributes.GetVertexInstanceUVs();
	// 只为真正填了数据的通道开 UV 槽：声明了 N 条但某条为空时不开，避免写出一整条零 UV。
	int32 ActiveTexCoordChannels = FMath::Clamp(
		MeshData.NumTexCoordChannels, 1, FCSGpuMeshCPUData::MaxTexCoordChannels);
	while (ActiveTexCoordChannels > 1 && MeshData.TexCoordChannels[ActiveTexCoordChannels - 1].IsEmpty())
	{
		--ActiveTexCoordChannels;
	}
	if (VertexInstanceUVs.GetNumChannels() < ActiveTexCoordChannels) VertexInstanceUVs.SetNumChannels(ActiveTexCoordChannels);

	int32 MaxMaterialSlot = 0;
	for (int32 Slot : MeshData.TriangleMaterialSlots) MaxMaterialSlot = FMath::Max(MaxMaterialSlot, Slot);
	TArray<FPolygonGroupID> PolygonGroupIDs;
	PolygonGroupIDs.Reserve(MaxMaterialSlot + 1);
	for (int32 Slot = 0; Slot <= MaxMaterialSlot; ++Slot)
	{
		const FPolygonGroupID PolygonGroupID = OutMeshDescription.CreatePolygonGroup();
		PolygonGroupMaterialSlotNames[PolygonGroupID] = CSStaticMeshAsset::MaterialSlotName(Slot);
		PolygonGroupIDs.Add(PolygonGroupID);
	}

	// 预留全部元素容量：百万级网格逐个 Create 会反复触发内部数组扩容+搬迁，是这段最大的固定开销。
	const int32 ExpectedTriangles = MeshData.Indices.Num() / 3;
	OutMeshDescription.ReserveNewVertices(MeshData.Positions.Num());
	OutMeshDescription.ReserveNewVertexInstances(ExpectedTriangles * 3);
	OutMeshDescription.ReserveNewTriangles(ExpectedTriangles);
	OutMeshDescription.ReserveNewPolygons(ExpectedTriangles);

	// MeshDescription 的元素创建不是线程安全的，但坐标变换是纯计算。先并行算好再串行灌入，
	// 百万级网格下这部分（每顶点一次双精度逆变换）原本是本函数的主要开销之一。
	const int32 PositionCount = MeshData.Positions.Num();
	TArray<FVector3f> LocalPositions;
	LocalPositions.SetNumUninitialized(PositionCount);
	TBitArray<> ValidPositions(false, PositionCount);
	{
		TArray<bool> ValidFlags;
		ValidFlags.SetNumUninitialized(PositionCount);
		ParallelFor(PositionCount, [&](int32 VertexIndex)
		{
			const FVector SourcePosition(MeshData.Positions[VertexIndex]);
			const FVector Position = bConvertToActorLocalSpace
				? ActorTransform.InverseTransformPosition(SourcePosition)
				: SourcePosition;
			const bool bPositionValid = IsFiniteVec(Position);
			ValidFlags[VertexIndex] = bPositionValid;
			LocalPositions[VertexIndex] = bPositionValid ? FVector3f(Position) : FVector3f::ZeroVector;
		});
		for (int32 VertexIndex = 0; VertexIndex < PositionCount; ++VertexIndex) ValidPositions[VertexIndex] = ValidFlags[VertexIndex];
	}

	TArray<FVertexID> VertexIDs;
	VertexIDs.Reserve(PositionCount);
	for (int32 VertexIndex = 0; VertexIndex < PositionCount; ++VertexIndex)
	{
		const FVertexID VertexID = OutMeshDescription.CreateVertex();
		VertexPositions[VertexID] = LocalPositions[VertexIndex];
		VertexIDs.Add(VertexID);
	}

	const float TransformHandedness = bConvertToActorLocalSpace && ActorTransform.GetDeterminant() < 0.0 ? -1.0f : 1.0f;

	auto AttributeIndex = [&MeshData](int32 AttributeCount, int32 PositionIndex, int32 CornerIndex)
	{
		return AttributeCount == MeshData.Indices.Num() ? CornerIndex : PositionIndex;
	};

	// 法线/切线的坐标变换同样是纯计算，按源数组一次性并行算好；下面的建面循环直接查表。
	// 注意按源数组长度（可能是 per-vertex 也可能是 per-corner）预计算，避免重复变换同一条目。
	TArray<FVector> TransformedNormals;
	TArray<FVector> TransformedTangents;
	{
		TransformedNormals.SetNumUninitialized(MeshData.Normals.Num());
		ParallelFor(MeshData.Normals.Num(), [&](int32 Index)
		{
			FVector Normal(MeshData.Normals[Index]);
			if (bConvertToActorLocalSpace) Normal = ActorTransform.GetRotation().UnrotateVector(Normal) * ActorTransform.GetScale3D();
			TransformedNormals[Index] = Normal.GetSafeNormal();
		});
		TransformedTangents.SetNumUninitialized(MeshData.Tangents.Num());
		ParallelFor(MeshData.Tangents.Num(), [&](int32 Index)
		{
			const FVector Tangent(MeshData.Tangents[Index]);
			TransformedTangents[Index] = (bConvertToActorLocalSpace ? ActorTransform.InverseTransformVector(Tangent) : Tangent).GetSafeNormal();
		});
	}

	int32 CreatedTriangleCount = 0;
	// 循环外复用，避免每个三角在堆上新建一个 3 元素 TArray（百万级三角 = 百万次分配）。
	TArray<FVertexInstanceID, TInlineAllocator<3>> VertexInstanceIDs;
	VertexInstanceIDs.SetNumUninitialized(3);
	for (int32 IndexOffset = 0; IndexOffset + 2 < MeshData.Indices.Num(); IndexOffset += 3)
	{
		const int32 SourceIndices[3] = {
			int32(MeshData.Indices[IndexOffset + 0]),
			int32(MeshData.Indices[IndexOffset + 1]),
			int32(MeshData.Indices[IndexOffset + 2])
		};
		if (!VertexIDs.IsValidIndex(SourceIndices[0]) || !VertexIDs.IsValidIndex(SourceIndices[1]) || !VertexIDs.IsValidIndex(SourceIndices[2])) continue;
		if (!ValidPositions[SourceIndices[0]] || !ValidPositions[SourceIndices[1]] || !ValidPositions[SourceIndices[2]]) continue;
		if (SourceIndices[0] == SourceIndices[1] || SourceIndices[1] == SourceIndices[2] || SourceIndices[0] == SourceIndices[2]) continue;

		const FVector3f P0 = VertexPositions[VertexIDs[SourceIndices[0]]];
		const FVector3f P1 = VertexPositions[VertexIDs[SourceIndices[1]]];
		const FVector3f P2 = VertexPositions[VertexIDs[SourceIndices[2]]];
		// UE uses counter-clockwise winding in a left-handed coordinate system, so the
		// geometric normal for StaticMesh attributes requires the reversed cross product.
		const FVector FaceNormal = FVector::CrossProduct(FVector(P2 - P0), FVector(P1 - P0)).GetSafeNormal();
		if (FaceNormal.IsNearlyZero()) continue;

		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			const int32 SourceIndex = SourceIndices[Corner];
			const int32 CornerIndex = IndexOffset + Corner;
			const FVertexInstanceID VertexInstanceID = OutMeshDescription.CreateVertexInstance(VertexIDs[SourceIndex]);

			const int32 NormalIndex = AttributeIndex(MeshData.Normals.Num(), SourceIndex, CornerIndex);
			const int32 TangentIndex = AttributeIndex(MeshData.Tangents.Num(), SourceIndex, CornerIndex);
			const int32 UVIndex = AttributeIndex(MeshData.TexCoords().Num(), SourceIndex, CornerIndex);
			FVector Normal = TransformedNormals[NormalIndex];
			if (!IsFiniteVec(Normal) || Normal.IsNearlyZero()) Normal = FaceNormal;
			// 不做逐角点半球校正（曾经是 dot(Normal, FaceNormal) < 0 就把该角点法线取反）。
			// FaceNormal 由 float32 角点位置相减再叉积得到，布尔切出的窄条/尖角碎片上这一步会
			// 因灾难性抵消而方向失真；于是同一个三角的三个角点各自去和一条不可靠的参考轴比较，
			// 三个里往往只有一个被判反 —— 症状正是「偶尔某个三角的某一个角点法线朝里、
			// 该角出现异常暗部」。
			// 即使 FaceNormal 可靠，背朝面法线的角点法线也多半是作者有意的（双面卡片、硬边烘焙、
			// 外扩 shell、近切向法线），逐角点翻转是破坏而非修复，还会在三角内部撕开着色。
			// ComputeShaderMeshBoolean.cpp 的属性重建段已按同一理由移除该校正，这里是漏下的最后
			// 一处：布尔结果在烘成 StaticMesh 时又被翻回去了。两处必须保持一致。
			// 零长度/非有限法线仍由上一行兜底，那条才是真正的安全网。
			FVector Tangent = TransformedTangents[TangentIndex];
			Tangent = (Tangent - Normal * FVector::DotProduct(Tangent, Normal)).GetSafeNormal();
			if (!IsFiniteVec(Tangent) || Tangent.IsNearlyZero())
			{
				const FVector Helper = FMath::Abs(Normal.Z) < 0.99 ? FVector::UpVector : FVector::ForwardVector;
				Tangent = FVector::CrossProduct(Helper, Normal).GetSafeNormal();
			}

			const FVector2f UV = MeshData.TexCoords()[UVIndex];
			const FVector2f SafeUV = FMath::IsFinite(UV.X) && FMath::IsFinite(UV.Y) ? UV : FVector2f::ZeroVector;
			FVector4f Color(1.0f, 1.0f, 1.0f, 1.0f);
			if (!MeshData.Colors.IsEmpty())
			{
				const int32 ColorIndex = AttributeIndex(MeshData.Colors.Num(), SourceIndex, CornerIndex);
				Color = MeshData.Colors[ColorIndex];
				if (!FMath::IsFinite(Color.X) || !FMath::IsFinite(Color.Y) || !FMath::IsFinite(Color.Z) || !FMath::IsFinite(Color.W)) Color = FVector4f(1.0f, 1.0f, 1.0f, 1.0f);
			}
			float BinormalSign = 1.0f;
			if (!MeshData.BinormalSigns.IsEmpty())
			{
				const int32 SignIndex = AttributeIndex(MeshData.BinormalSigns.Num(), SourceIndex, CornerIndex);
				BinormalSign = MeshData.BinormalSigns[SignIndex] < 0.0f ? -1.0f : 1.0f;
			}
			VertexInstanceNormals[VertexInstanceID] = FVector3f(Normal);
			VertexInstanceTangents[VertexInstanceID] = FVector3f(Tangent);
			// 法线不再被逐角点翻转，切线基的手性就不需要再补那个补偿符号；镜像变换那一项仍要保留。
			VertexInstanceBinormalSigns[VertexInstanceID] = BinormalSign * TransformHandedness;
			VertexInstanceColors[VertexInstanceID] = Color;
			VertexInstanceUVs.Set(VertexInstanceID, 0, SafeUV);
			// 额外 UV 通道与通道 0 等长（IsValid 已校验），沿用同一个角点下标。
			for (int32 Channel = 1; Channel < ActiveTexCoordChannels; ++Channel)
			{
				const TArray<FVector2f>& ChannelUVs = MeshData.TexCoordChannels[Channel];
				const FVector2f ChannelUV = ChannelUVs.IsValidIndex(UVIndex) ? ChannelUVs[UVIndex] : FVector2f::ZeroVector;
				const bool bFinite = FMath::IsFinite(ChannelUV.X) && FMath::IsFinite(ChannelUV.Y);
				VertexInstanceUVs.Set(VertexInstanceID, Channel, bFinite ? ChannelUV : FVector2f::ZeroVector);
			}
			VertexInstanceIDs[Corner] = VertexInstanceID;
		}

		const int32 TriangleIndex = IndexOffset / 3;
		const int32 RequestedSlot = MeshData.TriangleMaterialSlots.IsValidIndex(TriangleIndex)
			? MeshData.TriangleMaterialSlots[TriangleIndex]
			: 0;
		const int32 MaterialSlot = FMath::Clamp(RequestedSlot, 0, PolygonGroupIDs.Num() - 1);
		// 输入恒为三角形，直接建三角面，省掉 CreatePolygon 的 n-gon 三角化簿记。
		OutMeshDescription.CreateTriangle(PolygonGroupIDs[MaterialSlot], VertexInstanceIDs);
		++CreatedTriangleCount;
	}

	return CreatedTriangleCount > 0;
}

UStaticMesh* UCSGpuMeshComponent::BuildTransientStaticMesh(
	UObject* Outer,
	const FCSGpuMeshCPUData& MeshData,
	const TArray<UMaterialInterface*>& Materials,
	const FTransform& ActorTransform,
	bool bConvertToActorLocalSpace,
	bool bEnableNanite)
{
	if (!Outer) return nullptr;

	FMeshDescription MeshDescription;
	if (!BuildGpuMeshDescription(MeshData, ActorTransform, bConvertToActorLocalSpace, MeshDescription)) return nullptr;

	UStaticMesh* StaticMesh = NewObject<UStaticMesh>(Outer, NAME_None, RF_Transient);
	if (!StaticMesh) return nullptr;
	// Transient results are rebuilt from scratch every run, so the editable MeshDescription
	// copy is dead weight; skipping the commit avoids ~1.5 GiB of resident bulk data per mesh.
	if (!CSStaticMeshAsset::PopulateFromDescription(
		StaticMesh, MeshDescription, Materials, MeshData.TriangleMaterialSlots, false, bEnableNanite)) return nullptr;
	return StaticMesh;
}

#if WITH_EDITOR

UStaticMesh* UCSGpuMeshComponent::SaveGpuMeshDataToStaticMesh(
	const AActor* OwnerActor,
	const FCSGpuMeshCPUData& MeshData,
	const TArray<UMaterialInterface*>& Materials,
	const FTransform& ActorTransform,
	bool bConvertToActorLocalSpace,
	const FString& AssetPathAndName,
	bool bReplaceExistingAsset,
	bool bSaveAsset,
	bool bEnableNanite)
{
	static const TCHAR* LogPrefix = TEXT("[CSGpuMesh]");

	FString EffectiveAssetPath = AssetPathAndName.TrimStartAndEnd();
	if (EffectiveAssetPath.IsEmpty())
	{
		EffectiveAssetPath = BuildDefaultResultAssetPath(OwnerActor);
		if (EffectiveAssetPath.IsEmpty())
		{
			UE_LOG(LogTemp, Warning, TEXT("[CSGpuMesh] Save failed: could not derive a 'result' folder from the owning level (unsaved map?). Pass an explicit /Game/... path."));
			return nullptr;
		}
	}

	// 路径清洗/校验/建目录/重名判定全在公用 sink 里，这一步不改动任何资产。
	FCSStaticMeshAssetTarget Target;
	if (!CSStaticMeshAsset::ResolveTarget(EffectiveAssetPath, bReplaceExistingAsset, LogPrefix, Target)) return nullptr;

	// 几何先建，且刻意排在 PrepareMesh 之前：这一步失败过去会留下一个已被删除或已被清空材质槽的
	// 资产，而调用方只看到一个 nullptr（旧实现在这里连日志都没有）。现在失败时资产原封不动。
	const double SaveStartTime = FPlatformTime::Seconds();
	FMeshDescription MeshDescription;
	if (!BuildGpuMeshDescription(MeshData, ActorTransform, bConvertToActorLocalSpace, MeshDescription))
	{
		UE_LOG(LogTemp, Warning, TEXT("[CSGpuMesh] Save failed: could not build a mesh description for '%s' (empty or fully degenerate input?)."),
			*Target.SanitizedPath);
		return nullptr;
	}
	const double DescriptionBuiltTime = FPlatformTime::Seconds();

	UStaticMesh* StaticMesh = CSStaticMeshAsset::PrepareMesh(Target, LogPrefix);
	if (!StaticMesh) return nullptr;

	// Committed on purpose: this one is a real asset that must survive save/reload and stay editable.
	if (!CSStaticMeshAsset::PopulateFromDescription(
		StaticMesh, MeshDescription, Materials, MeshData.TriangleMaterialSlots, true, bEnableNanite))
	{
		UE_LOG(LogTemp, Warning, TEXT("[CSGpuMesh] Save failed: StaticMesh build failed for '%s'."), *Target.SanitizedPath);
		return nullptr;
	}
	const double MeshBuiltTime = FPlatformTime::Seconds();

	CSStaticMeshAsset::Finalize(StaticMesh, Target, bSaveAsset, LogPrefix);

	UE_LOG(LogTemp, Log, TEXT("[CSGpuMesh] save timing: meshDescription=%.3fs staticMeshBuild=%.3fs registry=%.3fs"),
		DescriptionBuiltTime - SaveStartTime,
		MeshBuiltTime - DescriptionBuiltTime,
		FPlatformTime::Seconds() - MeshBuiltTime);

	UE_LOG(LogTemp, Display, TEXT("[CSGpuMesh] %s '%s' (dirty): vertices=%d triangles=%d slots=%d"),
		Target.ExistingMesh ? TEXT("Overwrote") : TEXT("Saved"),
		*Target.SanitizedPath, MeshData.Positions.Num(), MeshData.Indices.Num() / 3, StaticMesh->GetStaticMaterials().Num());
	return StaticMesh;
}

#endif // WITH_EDITOR


UMaterialInterface* UCSGpuMeshComponent::GetDefaultSurfaceMaterial()
{
	return UMaterial::GetDefaultMaterial(MD_Surface);
}

UStaticMesh* UCSGpuMeshComponent::BuildStaticMesh(
	UObject* Outer,
	const AActor* OwnerActor,
	const FCSGpuMeshCPUData& MeshData,
	const TArray<UMaterialInterface*>& Materials,
	const FCSGpuMeshConvertOptions& Options,
	const FCSGpuMeshAssetOptions& AssetOptions)
{
	// 材质表优先取数据自带的 MeshData.Materials；调用方仍可用 Materials 参数覆盖（迁移期的
	// 旧调用点走这条）。两者都空时下面的兜底会按槽位数补默认材质。
	TArray<UMaterialInterface*> ResolvedMaterials;
	if (Materials.Num() > 0)
	{
		ResolvedMaterials = Materials;
	}
	else
	{
		ResolvedMaterials.Reserve(MeshData.Materials.Num());
		for (const TObjectPtr<UMaterialInterface>& Material : MeshData.Materials) ResolvedMaterials.Add(Material.Get());
	}

	// 槽位数至少要覆盖 TriangleMaterialSlots 里出现过的最大槽号，否则落盘时会因槽位缺失而丢面。
	int32 RequiredSlots = ResolvedMaterials.Num();
	for (int32 Slot : MeshData.TriangleMaterialSlots) RequiredSlots = FMath::Max(RequiredSlots, Slot + 1);
	if (RequiredSlots > ResolvedMaterials.Num()) ResolvedMaterials.SetNumZeroed(RequiredSlots);

	// 空槽兜底：注册表允许材质为空（源网格未指定），但输出网格带空槽会渲染成默认灰，
	// 且在编辑器里无法区分「未指定」与「指定了灰材质」。统一填引擎默认表面材质，
	// 槽位数量和顺序不变，用户仍可逐槽替换。
	if (Options.bFillEmptySlotsWithDefaultMaterial)
	{
		UMaterialInterface* DefaultMaterial = GetDefaultSurfaceMaterial();
		for (UMaterialInterface*& Material : ResolvedMaterials)
		{
			if (!Material) Material = DefaultMaterial;
		}
	}

	// 与 BuildMeshDescription 同一判据：数据已是局部空间就不再变换。
	const bool bNeedsBake = Options.bBakeToLocalSpace
		&& MeshData.SourceSpace == FCSGpuMeshCPUData::ESpace::World;

	if (AssetOptions.bTransient)
	{
		return BuildTransientStaticMesh(
			Outer, MeshData, ResolvedMaterials, Options.TargetTransform, bNeedsBake, AssetOptions.bEnableNanite);
	}

#if WITH_EDITOR
	return SaveGpuMeshDataToStaticMesh(
		OwnerActor, MeshData, ResolvedMaterials, Options.TargetTransform, bNeedsBake,
		AssetOptions.AssetPath, AssetOptions.bReplaceExisting, AssetOptions.bSaveToDisk,
		AssetOptions.bEnableNanite);
#else
	// 非编辑器构建没有资产系统，只能退回 transient。
	return BuildTransientStaticMesh(
		Outer, MeshData, ResolvedMaterials, Options.TargetTransform, bNeedsBake, AssetOptions.bEnableNanite);
#endif
}
