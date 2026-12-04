#include "CSPlaneDeformInternal.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
#include "Serialization/MemoryReader.h"
#include "Landscape.h"
#include "LandscapeEdit.h"
#include "LandscapeEditLayer.h"
#include "LandscapeInfo.h"
#include "LandscapeComponent.h"
#include "Engine/Texture2D.h"

namespace CSPlaneDeform
{
bool ReadSculptHeights(ALandscape* Landscape,FGuid BeforeLayer,const FIntRect& Rect,TArray<uint16>& Out)
{
	if (!Landscape || !Landscape->GetLandscapeInfo()) return false;
	const int32 Count=(Rect.Width()+1)*(Rect.Height()+1);
	Out.Init(32768,Count); TArray<uint16> LayerData; bool Found=false;

	for (const auto& Layer:Landscape->GetLayersConst())
	{
		if (!Layer.EditLayer) continue;
		if (Layer.EditLayer->GetGuid()==BeforeLayer) break;
		// Standard sculpt layers use additive height blending. Do not feed this tool's
		// procedural output back into its own input or approximate other procedural layers.
		if (!Layer.EditLayer->IsA<ULandscapeEditLayer>()) continue;
		Found=true;
		if (!Layer.EditLayer->IsVisible()) continue;
		LayerData.Init(32768,Count);
		TMap<UTexture2D*,const FColor*> Locked;
		for (const auto& Pair:Landscape->GetLandscapeInfo()->XYtoComponentMap)
		{
			const auto* C=Pair.Value; if (!C) continue;
			const FIntPoint Start=C->GetSectionBase();
			const FIntRect Region(FMath::Max(Start.X,Rect.Min.X),FMath::Max(Start.Y,Rect.Min.Y),FMath::Min(Start.X+C->ComponentSizeQuads,Rect.Max.X)+1,FMath::Min(Start.Y+C->ComponentSizeQuads,Rect.Max.Y)+1);
			if (Region.Width()<=0 || Region.Height()<=0) continue;
			const auto* Data=C->GetLayerData(Layer.EditLayer->GetGuid());
			UTexture2D* Texture=Data?Data->HeightmapData.Texture.Get():nullptr;
			if (!Texture || !Texture->Source.IsValid()) continue;
			auto& Pixels=Locked.FindOrAdd(Texture);
			if (!Pixels) Pixels=reinterpret_cast<const FColor*>(Texture->Source.LockMipReadOnly(0));
			if (!Pixels) continue;
			const int32 W=Texture->Source.GetSizeX(),H=Texture->Source.GetSizeY();
			const int32 OX=int32(C->HeightmapScaleBias.Z*W),OY=int32(C->HeightmapScaleBias.W*H);
			for (int32 Y=Region.Min.Y;Y<Region.Max.Y;++Y) for (int32 X=Region.Min.X;X<Region.Max.X;++X)
			{
				const int32 LX=X-Start.X,LY=Y-Start.Y;
				const int32 TX=OX+LX+FMath::Min(LX/C->SubsectionSizeQuads,C->NumSubsections-1);
				const int32 TY=OY+LY+FMath::Min(LY/C->SubsectionSizeQuads,C->NumSubsections-1);
				if (TX<0 || TY<0 || TX>=W || TY>=H) continue;
				const FColor V=Pixels[TY*W+TX]; LayerData[(Y-Rect.Min.Y)*(Rect.Width()+1)+X-Rect.Min.X]=uint16((uint16(V.R)<<8)|V.G);
			}
		}
		for (const auto& Pair:Locked) if (Pair.Value) Pair.Key->Source.UnlockMip(0);
		const float Alpha=Layer.EditLayer->GetAlphaForTargetType(ELandscapeToolTargetType::Heightmap);
		for (int32 J=0;J<Count;++J) Out[J]=uint16(FMath::Clamp(FMath::RoundToInt(float(Out[J])+Alpha*(int32(LayerData[J])-32768)),0,65535));
	}
	return Found;
}
template<typename T> static bool ReadArray(FMemoryReader& Reader,TArray<T>& Values)
{
	uint32 Count=0; Reader << Count;
	const int64 Bytes=int64(Count)*sizeof(T);
	if (Reader.IsError() || Bytes>Reader.TotalSize()-Reader.Tell() || Count>10000000) return false;
	Values.SetNumUninitialized(Count);
	Reader.Serialize(Values.GetData(),Bytes);
	return !Reader.IsError();
}
bool LoadLibrary(FLibrary& Out,FString& Error)
{
	auto Plugin=IPluginManager::Get().FindPlugin(TEXT("PCGPlugins"));
	TArray<uint8> Bytes;
	if (!Plugin || !FFileHelper::LoadFileToArray(Bytes,*(Plugin->GetBaseDir()/TEXT("Resources/PlaneDeform/Library.bin"))))
	{
		Error=TEXT("Missing PCGPlugins/Resources/PlaneDeform/Library.bin. Run Scripts/PlaneDeform/PrepareLibrary.py.");
		return false;
	}
	FMemoryReader Reader(Bytes,true); uint32 Magic=0,Version=0; Reader << Magic << Version;
	if (Magic!=0x50444C31 || Version!=3 || !ReadArray(Reader,Out.Assets) || !ReadArray(Reader,Out.Nodes)
		|| !ReadArray(Reader,Out.Triangles) || !ReadArray(Reader,Out.Samples) || !ReadArray(Reader,Out.Reference)
		|| !ReadArray(Reader,Out.Contacts) || !ReadArray(Reader,Out.Frames) || !ReadArray(Reader,Out.Flow) || !ReadArray(Reader,Out.Openings) || Reader.Tell()!=Reader.TotalSize()
		|| Out.Flow.Num()!=Out.Triangles.Num()/3
		|| Out.Assets.Num()!=5 || Out.Contacts.Num()!=5 || Out.Frames.Num()!=5)
	{
		Error=TEXT("Invalid PlaneDeform library format."); return false;
	}
	for (const FAsset& A:Out.Assets)
	{
		if (!Out.Nodes.IsValidIndex(A.Data.X) || A.Data.Y<0 || A.Data.Z<=0 || A.Data.Y+A.Data.Z>Out.Samples.Num()
			|| A.Reference.X<0 || A.Reference.Y<=0 || int64(A.Reference.X)+int64(A.Reference.Y)*3>Out.Reference.Num()
			|| A.Reference.Z<0 || A.Reference.W<0 || int64(A.Reference.Z)+A.Reference.W>Out.Openings.Num())
		{
			Error=TEXT("Invalid PlaneDeform geometry range."); return false;
		}
		Out.Halo=FMath::Max(Out.Halo,(FVector3f(A.Hi)-FVector3f(A.Lo)).Size());
	}
	for (const FVector4f& P:Out.Reference) Out.Halo=FMath::Max(Out.Halo,FVector3f(P).Size()*2);
	return true;
}
FPose MakePose(const FMatrix44f& Matrix,int32 Asset)
{
	const FMatrix44f Inverse=Matrix.Inverse();
	FPose P;
	FMemory::Memcpy(&P.X,&Matrix,sizeof(FMatrix44f));
	FMemory::Memcpy(&P.IX,&Inverse,sizeof(FMatrix44f));
	P.Origin.W=float(Asset);
	return P;
}
FTransform UnrealPose(const FPose& P)
{
	FMatrix M=FMatrix::Identity;
	const FVector X=ToUnreal(FVector3f(P.X))*.01;
	const FVector Y=ToUnreal(-FVector3f(P.Z))*.01;
	const FVector Z=ToUnreal(FVector3f(P.Y))*.01;
	const FVector Origin=ToUnreal(FVector3f(P.Origin));
	M.SetAxes(&X,&Y,&Z,&Origin);
	return FTransform(M);
}
FPose SourcePose(const FMLScatterPlacement& P)
{
	FMatrix44f M=FMatrix44f::Identity;
	const FVector3f X=ToSource(P.Transform.TransformVector(FVector(100,0,0)));
	const FVector3f Y=ToSource(P.Transform.TransformVector(FVector(0,0,100)));
	const FVector3f Z=ToSource(P.Transform.TransformVector(FVector(0,-100,0)));
	const FVector3f Origin=ToSource(P.Transform.GetLocation());
	M.SetAxes(&X,&Y,&Z,&Origin);
	return MakePose(M,P.AssetIndex);
}
}
