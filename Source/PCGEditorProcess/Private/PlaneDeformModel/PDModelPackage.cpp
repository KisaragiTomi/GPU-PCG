#include "PlaneDeformModel/PDModelPackage.h"

#include "Interfaces/IPluginManager.h"
#include "IPlaneDeformInference.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "NNE.h"
#include "NNEModelData.h"
#include "NNERuntimeRDG.h"
#include "NNETypes.h"
#include "RenderGraphBuilder.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Package.h"

namespace PlaneDeformModel
{
	namespace
	{
		constexpr uint32 Magic = 0x314D4450;      // 'PDM1'
		constexpr uint32 Version = 1;
		constexpr int32 EntryBytes = 96;
		const TCHAR* Runtime = TEXT("NNERuntimeORTDml");

		FCriticalSection Lock;
		TSharedPtr<FPackage, ESPMode::ThreadSafe> Cached;
		FString CachedError;
	}

	FString FPackage::DefaultDirectory()
	{
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("PCGPlugins"));
		return Plugin.IsValid() ? FPaths::Combine(Plugin->GetBaseDir(), TEXT("Resources/PlaneDeform/Model")) : FString();
	}

	TSharedPtr<FPackage, ESPMode::ThreadSafe> FPackage::Get(FString* Error)
	{
		check(IsInGameThread());
		FScopeLock Scope(&Lock);
		if (!Cached.IsValid() && CachedError.IsEmpty())
		{
			auto Package = MakeShared<FPackage, ESPMode::ThreadSafe>();
			if (Package->Load(DefaultDirectory(), CachedError)) Cached = Package;
		}
		if (Error) *Error = CachedError;
		return Cached;
	}

	bool FPackage::ReadContainer(const FString& Path, FString& Error)
	{
		TArray64<uint8> File;
		if (!FFileHelper::LoadFileToArray(File, *Path))
		{
			Error = FString::Printf(TEXT("Cannot read %s"), *Path);
			return false;
		}
		auto U32 = [&File](int64 At) { uint32 V; FMemory::Memcpy(&V, File.GetData()+At, 4); return V; };
		auto U64 = [&File](int64 At) { uint64 V; FMemory::Memcpy(&V, File.GetData()+At, 8); return V; };
		if (File.Num() < 16 || U32(0) != Magic || U32(4) != Version)
		{
			Error = FString::Printf(TEXT("%s is not a PDM1 v%u container"), *Path, Version);
			return false;
		}
		const int64 Count = U32(8);
		if (16+Count*EntryBytes > File.Num())
		{
			Error = TEXT("PDM1 table exceeds the file");
			return false;
		}
		for (int64 I = 0; I < Count; ++I)
		{
			const int64 At = 16+I*EntryBytes;
			const char* NameBytes = reinterpret_cast<const char*>(File.GetData()+At);
			const FString Name(FCStringAnsi::Strnlen(NameBytes, 48), NameBytes);
			FArray Array;
			Array.DType = U32(At+48);
			const uint32 Rank = U32(At+52);
			const uint64 Offset = U64(At+80), Bytes = U64(At+88);
			if (Array.DType > 2 || Rank > 6 || Offset+Bytes > uint64(File.Num()))
			{
				Error = FString::Printf(TEXT("PDM1 entry %s is invalid"), *Name);
				return false;
			}
			int64 Elements = 1;
			for (uint32 D = 0; D < Rank; ++D)
			{
				Array.Shape.Add(U32(At+56+4*D));
				Elements *= Array.Shape.Last();
			}
			if (Elements*(Array.DType == 2 ? 1 : 4) != int64(Bytes))
			{
				Error = FString::Printf(TEXT("PDM1 entry %s: shape and size differ"), *Name);
				return false;
			}
			Array.Bytes.SetNumUninitialized(Bytes);
			FMemory::Memcpy(Array.Bytes.GetData(), File.GetData()+Offset, Bytes);
			Arrays.Add(Name, MoveTemp(Array));
		}
		return true;
	}

	bool FPackage::CreateInstance(const FString& File, TConstArrayView<TArray<uint32>> InputShapes, TStrongObjectPtr<UNNEModelData>& Data,
		TSharedPtr<UE::NNE::IModelRDG>& Model, TSharedPtr<UE::NNE::IModelInstanceRDG>& Instance, FString& Error)
	{
		TArray64<uint8> Bytes;
		if (!FFileHelper::LoadFileToArray(Bytes, *FPaths::Combine(Directory, File)))
		{
			Error = FString::Printf(TEXT("Cannot read %s"), *File);
			return false;
		}
		Data.Reset(NewObject<UNNEModelData>(GetTransientPackage()));
		Data->Init(TEXT("onnx"), TConstArrayView64<uint8>(Bytes.GetData(), Bytes.Num()));
		TWeakInterfacePtr<INNERuntimeRDG> Rdg = UE::NNE::GetRuntime<INNERuntimeRDG>(Runtime);
		if (!Rdg.IsValid())
		{
			Error = FString::Printf(TEXT("NNE runtime %s is not available (needs D3D12 and DirectML); RDG runtimes: %s"), Runtime,
				*FString::Join(UE::NNE::GetAllRuntimeNames<INNERuntimeRDG>(), TEXT(", ")));
			return false;
		}
		if (Rdg->CanCreateModelRDG(TObjectPtr<UNNEModelData>(Data.Get())) != INNERuntimeRDG::ECanCreateModelRDGStatus::Ok)
		{
			Error = FString::Printf(TEXT("%s cannot create %s"), Runtime, *File);
			return false;
		}
		Model = Rdg->CreateModelRDG(TObjectPtr<UNNEModelData>(Data.Get()));
		Instance = Model.IsValid() ? Model->CreateModelInstanceRDG() : nullptr;
		if (!Instance.IsValid())
		{
			Error = FString::Printf(TEXT("%s could not instantiate %s"), Runtime, *File);
			return false;
		}
		TArray<UE::NNE::FTensorShape> Shapes;
		for (const TArray<uint32>& S : InputShapes) Shapes.Add(UE::NNE::FTensorShape::Make(S));
		if (Instance->SetInputTensorShapes(Shapes) != UE::NNE::EResultStatus::Ok)
		{
			Error = FString::Printf(TEXT("%s rejected the input shapes of %s"), Runtime, *File);
			return false;
		}
		return true;
	}

	bool FPackage::Load(const FString& InDirectory, FString& Error)
	{
		Directory = InDirectory;
		RuntimeName = Runtime;
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *FPaths::Combine(Directory, TEXT("PlaneDeformModel.json"))))
		{
			Error = FString::Printf(TEXT("No PlaneDeformModel.json in %s (run tools/export_ue_model.py)"), *Directory);
			return false;
		}
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Manifest) || !Manifest.IsValid())
		{
			Error = TEXT("PlaneDeformModel.json is not valid JSON");
			return false;
		}
		if (!ReadContainer(FPaths::Combine(Directory, TEXT("PlaneDeformModel.bin")), Error)) return false;
		if (!BuildRolloutTables(Error)) return false;
		Inference = FModuleManager::LoadModulePtr<IPlaneDeformInference>(TEXT("PlaneDeformInference"));
		if (!Inference) Error = TEXT("PlaneDeformInference module is unavailable.");
		return Inference != nullptr;
	}

	bool FPackage::LoadReferenceNetworks(FString& Error)
	{
		check(IsInGameThread());
		if (Encoder && Decoder) return true;
		const TArray<uint32> X = {1, Shape::Channels, Shape::X, Shape::Y, Shape::Z}, Condition = {1, 2};
		const TArray<uint32> E1 = {1, 32, 128, 128, 64}, E2 = {1, 64, 64, 64, 32}, E3 = {1, 128, 32, 32, 16}, Mid = {1, 256, 16, 16, 8};
		const TArray<uint32> EncoderInputs[] = {X, Condition};
		const TArray<uint32> DecoderInputs[] = {E1, E2, E3, Mid};
		return CreateInstance(TEXT("policy_encoder.onnx"), EncoderInputs, EncoderData, EncoderModel, Encoder, Error)
			&& CreateInstance(TEXT("policy_decoder.onnx"), DecoderInputs, DecoderData, DecoderModel, Decoder, Error);
	}

	FRDGBufferRef FPackage::CreateTensor(FRDGBuilder& Graph, uint64 Elements, uint32 BytesPerElement, const TCHAR* Name)
	{
		// Byte-addressed and rounded up to 4 bytes, as DirectML requires; float16 tensors are read as packed pairs.
		const uint64 Bytes = Align(FMath::Max<uint64>(Elements*BytesPerElement, 4), 4);
		FRDGBufferDesc Desc = FRDGBufferDesc::CreateBufferDesc(4, uint32(Bytes/4));
		Desc.Usage |= EBufferUsageFlags::NNE;
		return Graph.CreateBuffer(Desc, Name);
	}

	TArray<FVector4f> FPackage::Rows4(const FString& Name, int32 Width) const
	{
		TArray<FVector4f> Out;
		const FArray* A = Find(Name);
		if (!A || A->DType != 0) return Out;
		const TConstArrayView64<float> V = A->View<float>();
		for (int64 I = 0; I+Width <= V.Num(); I += Width) Out.Add(FVector4f(V[I], V[I+1], V[I+2], Width > 3 ? V[I+3] : 0.f));
		return Out;
	}

	TArray<FIntPoint> FPackage::Ranges(const FString& Name) const
	{
		TArray<FIntPoint> Out;
		const FArray* A = Find(Name);
		if (!A || A->DType != 1) return Out;
		const TConstArrayView64<int32> V = A->View<int32>();
		for (int64 I = 0; I+1 < V.Num(); ++I) Out.Add(FIntPoint(V[I], V[I+1]-V[I]));
		return Out;
	}

	FGpuTables FPackage::RegisterTables(FRDGBuilder& Graph) const
	{
		check(IsInRenderingThread());
		auto Register = [&Graph](TRefCountPtr<FRDGPooledBuffer>& Pooled, const auto& Data, const TCHAR* Name)
		{
			if (Pooled.IsValid()) return Graph.RegisterExternalBuffer(Pooled, Name);
			using FElement = typename TRemoveReference<decltype(Data)>::Type::ElementType;
			FRDGBufferRef Buffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FElement), FMath::Max(1, Data.Num())), Name);
			Graph.QueueBufferUpload(Buffer, Data.GetData(), Data.Num()*sizeof(FElement), ERDGInitialDataFlags::None);
			Pooled = Graph.ConvertToExternalBuffer(Buffer);
			return Buffer;
		};
		FGpuTables Tables;
		Tables.SurfacePoints = Register(SurfacePoints, Rows4(TEXT("asset/surface_points"), 3), TEXT("PD.SurfacePoints"));
		Tables.SurfaceRange = Register(SurfaceRange, Ranges(TEXT("asset/surface_ptr")), TEXT("PD.SurfaceRange"));
		Tables.FlowPoints = Register(FlowPoints, Rows4(TEXT("asset/flow_points"), 4), TEXT("PD.FlowPoints"));
		Tables.FlowDirections = Register(FlowDirections, Rows4(TEXT("asset/flow_directions"), 4), TEXT("PD.FlowDirections"));
		Tables.FlowRange = Register(FlowRange, Ranges(TEXT("asset/flow_ptr")), TEXT("PD.FlowRange"));
		return Tables;
	}

	FRDGBufferRef FPackage::RegisterArray(FRDGBuilder& Graph, const FString& Name, int32 RowWidth) const
	{
		check(IsInRenderingThread());
		TRefCountPtr<FRDGPooledBuffer>& Pooled = PooledArrays.FindOrAdd(Name);
		if (Pooled.IsValid()) return Graph.RegisterExternalBuffer(Pooled, *Name);
		const FArray* A = Find(Name);
		checkf(A && A->DType != 2, TEXT("PlaneDeformModel.bin has no 4-byte array %s"), *Name);
		const int64 Elements = A->Bytes.Num()/4;
		TArray<uint32> Words;
		if (RowWidth <= 0) Words.Append(A->View<uint32>().GetData(), Elements);
		else
		{
			const TConstArrayView64<uint32> Source = A->View<uint32>();
			for (int64 Row = 0; Row*RowWidth < Elements; ++Row)
				for (int32 K = 0; K < 4; ++K) Words.Add(K < RowWidth ? Source[Row*RowWidth+K] : 0u);
		}
		const uint32 Stride = RowWidth <= 0 ? 4 : 16;
		FRDGBufferRef Buffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(Stride, FMath::Max(1, Words.Num()*4/int32(Stride))), *Name);
		if (Words.Num()) Graph.QueueBufferUpload(Buffer, Words.GetData(), Words.Num()*4, ERDGInitialDataFlags::None);
		Pooled = Graph.ConvertToExternalBuffer(Buffer);
		return Buffer;
	}

	float FPackage::MaxPlaneDiagonal() const
	{
		const FArray* Lo = Find(TEXT("rules/plane_lo"));
		const FArray* Hi = Find(TEXT("rules/plane_hi"));
		float Best = 0;
		if (!Lo || !Hi) return Best;
		const TConstArrayView64<float> L = Lo->View<float>(), H = Hi->View<float>();
		for (int64 I = 0; I+2 < L.Num(); I += 3) Best = FMath::Max(Best, float(FVector3d(H[I]-L[I], H[I+1]-L[I+1], H[I+2]-L[I+2]).Length()));
		return Best;
	}

	uint32 FPackage::BytesOf(const TCHAR* Binding) const
	{
		const TSharedPtr<FJsonObject>* Onnx;
		const TSharedPtr<FJsonObject>* Types;
		FString Type;
		if (Manifest.IsValid() && Manifest->TryGetObjectField(TEXT("onnx"), Onnx) && (*Onnx)->TryGetObjectField(TEXT("dtypes"), Types)
			&& (*Types)->TryGetStringField(Binding, Type)) return Type == TEXT("float16") ? 2 : 4;
		return 4;
	}

	bool FPackage::EnqueueEncoder(FRDGBuilder& Graph, FRDGBufferRef X, FRDGBufferRef Condition, FRDGBufferRef Count, FRDGBufferRef More,
		FRDGBufferRef E1, FRDGBufferRef E2, FRDGBufferRef E3, FRDGBufferRef Mid) const
	{
		check(IsInRenderingThread());
		const UE::NNE::FTensorBindingRDG Inputs[] = {{X}, {Condition}};
		const UE::NNE::FTensorBindingRDG Outputs[] = {{Count}, {More}, {E1}, {E2}, {E3}, {Mid}};
		return Encoder->EnqueueRDG(Graph, Inputs, Outputs) == UE::NNE::EResultStatus::Ok;
	}

	bool FPackage::EnqueueDecoder(FRDGBuilder& Graph, FRDGBufferRef E1, FRDGBufferRef E2, FRDGBufferRef E3, FRDGBufferRef Mid,
		FRDGBufferRef Heat, FRDGBufferRef Features) const
	{
		check(IsInRenderingThread());
		const UE::NNE::FTensorBindingRDG Inputs[] = {{E1}, {E2}, {E3}, {Mid}};
		const UE::NNE::FTensorBindingRDG Outputs[] = {{Heat}, {Features}};
		return Decoder->EnqueueRDG(Graph, Inputs, Outputs) == UE::NNE::EResultStatus::Ok;
	}
}
