// Native CSPlaneDeform model (no Python): the exported policy and critic, loaded once per editor session.
// Files come from AutoregressiveSceneGen tools/export_ue_model.py into Resources/PlaneDeform/Model:
//   policy_encoder.onnx / policy_decoder.onnx  the policy U-Net split at the skip connections, run by NNE on DirectML (RDG)
//   PlaneDeformModel.bin                       PDM1 container of named arrays (head weights, constants, asset tables)
//   PlaneDeformModel.json                      manifest (sources, hashes, ONNX bindings, constants)
#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "RenderGraphResources.h"
#include "UObject/StrongObjectPtr.h"

class FRDGBuilder;
class FRDGBuffer;
using FRDGBufferRef = FRDGBuffer*;
class UNNEModelData;
class IPlaneDeformInference;
namespace UE::NNE { class IModelRDG; class IModelInstanceRDG; }

namespace PlaneDeformModel
{
	/** Tensor sizes of the policy halves (static shapes, batch 1); element types per binding come from the manifest (FPackage::BytesOf). */
	namespace Shape
	{
		constexpr int32 X = 128, Y = 128, Z = 64, Channels = 28, Classes = 10, Features = 48;
		constexpr uint64 Voxels = uint64(X)*Y*Z;
		constexpr uint64 Input = Voxels*Channels;
		constexpr uint64 E1 = Voxels*32, E2 = Voxels/8*64, E3 = Voxels/64*128, Mid = Voxels/512*256;
		constexpr uint64 Heat = Voxels*Classes, Feature = Voxels*Features;
	}

	/** One named array of the PDM1 container. */
	struct FArray
	{
		uint32 DType = 0;                                        // 0 float32, 1 int32, 2 uint8
		TArray<int64> Shape;
		TArray64<uint8> Bytes;
		template<typename T> TConstArrayView64<T> View() const { return TConstArrayView64<T>(reinterpret_cast<const T*>(Bytes.GetData()), Bytes.Num()/int64(sizeof(T))); }
	};

	/** Asset tables of the package on the GPU, registered in one graph (uploaded once per session). */
	struct FGpuTables
	{
		FRDGBufferRef SurfacePoints = nullptr, SurfaceRange = nullptr;       // footprint samples (float4) and [start, count] per geo
		FRDGBufferRef FlowPoints = nullptr, FlowDirections = nullptr, FlowRange = nullptr;   // flow atlases: point + area, tangent + confidence
	};

	/** The exported model. NNE model instances are created on the game thread; EnqueueEncoder / EnqueueDecoder run on the render thread. */
	class FPackage
	{
	public:
		static FString DefaultDirectory();
		/** The session's package, loaded on first use from DefaultDirectory(); null (with Error) if it cannot be loaded. */
		static TSharedPtr<FPackage, ESPMode::ThreadSafe> Get(FString* Error = nullptr);
		bool Load(const FString& Directory, FString& Error);
		bool LoadReferenceNetworks(FString& Error);
		IPlaneDeformInference* Inference = nullptr;
		const FArray* Find(const FString& Name) const { return Arrays.Find(Name); }

		/** Encoder: X [1,28,128,128,64], Condition [1,2] = (1, log1p(cap)/ln 9) -> Count [1] (log lambda), More [1] (logit), E1..Mid. */
		bool EnqueueEncoder(FRDGBuilder& Graph, FRDGBufferRef X, FRDGBufferRef Condition, FRDGBufferRef Count, FRDGBufferRef More,
			FRDGBufferRef E1, FRDGBufferRef E2, FRDGBufferRef E3, FRDGBufferRef Mid) const;
		/** Decoder: E1..Mid -> Heat [1,10,128,128,64] logits, Features [1,48,128,128,64]. */
		bool EnqueueDecoder(FRDGBuilder& Graph, FRDGBufferRef E1, FRDGBufferRef E2, FRDGBufferRef E3, FRDGBufferRef Mid,
			FRDGBufferRef Heat, FRDGBufferRef Features) const;
		/** A tensor buffer the NNE runtime can bind (Usage includes NNE); BytesPerElement 4 (float32) or 2 (float16). */
		static FRDGBufferRef CreateTensor(FRDGBuilder& Graph, uint64 Elements, uint32 BytesPerElement, const TCHAR* Name);
		/** Element size of an ONNX binding (x, condition, count, more, e1, e2, e3, mid, heat, features): 2 for float16, else 4. */
		uint32 BytesOf(const TCHAR* Binding) const;
		/** Render thread: the asset tables in Graph, uploaded on first use and kept for the session. */
		FGpuTables RegisterTables(FRDGBuilder& Graph) const;
		/** A float array of the container as float4 rows (Width 3 or 4 floats per row). */
		TArray<FVector4f> Rows4(const FString& Name, int32 Width) const;
		/** [start, count] per entry of a cumulative pointer array of the container. */
		TArray<FIntPoint> Ranges(const FString& Name) const;
		/** Render thread: a container array as a structured buffer, uploaded on first use and kept for the session.
		 *  RowWidth 0 keeps the 4-byte elements as they are; RowWidth 1-4 pads rows of that many elements to 16 bytes (float4 / int4). */
		FRDGBufferRef RegisterArray(FRDGBuilder& Graph, const FString& Name, int32 RowWidth = 0) const;
		/** Largest deformation-plane box diagonal of the rule assets (m). */
		float MaxPlaneDiagonal() const;

		// Built once from the loaded model; rollouts only read these tables.
		TArray<FIntPoint> SurfaceRanges;
		TArray<FVector3d> GridDegrees;
		TArray<FMatrix44d> GridRelative;
		TArray<TArray<int32>> Smaller;
		TArray<float> GeoRadius;
		double CoverageReach=0, PivotReach=0;
		TSharedPtr<FJsonObject> Manifest;
		TMap<FString, FArray> Arrays;
		FString Directory, RuntimeName;

	private:
		bool CreateInstance(const FString& File, TConstArrayView<TArray<uint32>> InputShapes, TStrongObjectPtr<UNNEModelData>& Data,
			TSharedPtr<UE::NNE::IModelRDG>& Model, TSharedPtr<UE::NNE::IModelInstanceRDG>& Instance, FString& Error);
		bool BuildRolloutTables(FString& Error);
		bool ReadContainer(const FString& Path, FString& Error);

		TStrongObjectPtr<UNNEModelData> EncoderData, DecoderData;
		TSharedPtr<UE::NNE::IModelRDG> EncoderModel, DecoderModel;
		TSharedPtr<UE::NNE::IModelInstanceRDG> Encoder, Decoder;
		mutable TRefCountPtr<FRDGPooledBuffer> SurfacePoints, SurfaceRange, FlowPoints, FlowDirections, FlowRange;
		mutable TMap<FString, TRefCountPtr<FRDGPooledBuffer>> PooledArrays;
	};
}
