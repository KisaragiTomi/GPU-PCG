#include "IPlaneDeformInference.h"
#include "ID3D12DynamicRHI.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Modules/ModuleManager.h"
#include "NNEOnnxruntime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Windows/WindowsHWrapper.h"

namespace
{
	struct FTensorLayout
	{
		std::vector<int64_t> Shape;
		ONNXTensorElementDataType Type;

		explicit FTensorLayout(Ort::TypeInfo Info)
		{
			const auto Tensor = Info.GetTensorTypeAndShapeInfo();
			Shape = Tensor.GetShape();
			Type = Tensor.GetElementType();
		}
	};

	struct FBoundBuffer
	{
		const OrtDmlApi& Dml;
		void* Allocation = nullptr;
		Ort::Value Value{nullptr};

		explicit FBoundBuffer(const OrtDmlApi& InDml) : Dml(InDml) {}
		FBoundBuffer(const FBoundBuffer&) = delete;
		void Bind(FRHIBuffer* Buffer, const FTensorLayout& Layout, const Ort::MemoryInfo& Location)
		{
			ID3D12Resource* Resource = GetID3D12DynamicRHI()->RHIGetResource(Buffer);
			Ort::ThrowOnError(Dml.CreateGPUAllocationFromD3DResource(Resource, &Allocation));
			Value = Ort::Value::CreateTensor(Location, Allocation, Buffer->GetSize(), Layout.Shape.data(), Layout.Shape.size(), Layout.Type);
		}
		~FBoundBuffer()
		{
			Value = Ort::Value{nullptr};
			if (Allocation) Ort::Status Released{Dml.FreeGPUAllocation(Allocation)};
		}
	};

	class FPolicy
	{
	public:
		FPolicy(const FString& Directory, const OrtDmlApi& InDml) : Dml(InDml)
		{
			ID3D12Device* Device = GetID3D12DynamicRHI()->RHIGetDevice(0);
			D3D12_COMMAND_QUEUE_DESC Desc{};
			Desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
			ThrowIfFailed(Device->CreateCommandQueue(&Desc, IID_PPV_ARGS(Queue.GetInitReference())));
			Queue->SetName(L"PlaneDeform ML");
			ThrowIfFailed(Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(Fence.GetInitReference())));
			TRefCountPtr<IDMLDevice> DmlDevice;
			ThrowIfFailed(DMLCreateDevice(Device, DML_CREATE_DEVICE_FLAG_NONE, IID_PPV_ARGS(DmlDevice.GetInitReference())));
			Ort::SessionOptions Options;
			Options.DisableMemPattern().SetExecutionMode(ORT_SEQUENTIAL).SetGraphOptimizationLevel(ORT_ENABLE_ALL);
			Options.SetIntraOpNumThreads(1).SetInterOpNumThreads(1);
			Ort::ThrowOnError(Dml.SessionOptionsAppendExecutionProvider_DML1(Options, DmlDevice, Queue));
			Encoder = Ort::Session(Env, *FPaths::Combine(Directory, TEXT("policy_encoder.onnx")), Options);
			Decoder = Ort::Session(Env, *FPaths::Combine(Directory, TEXT("policy_decoder.onnx")), Options);
		}

		bool Evaluate(FRHIBuffer* Input, const float (&Condition)[2], FRHIBuffer* Heat, FRHIBuffer* Features, float& Count, float& More, TFunctionRef<bool()> WaitForWork)
		{
			const Ort::MemoryInfo Cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
			const Ort::MemoryInfo Gpu("DML", OrtDeviceAllocator, 0, OrtMemTypeDefault);
			FBoundBuffer X(Dml), HeatTensor(Dml), FeatureTensor(Dml);
			X.Bind(Input, FTensorLayout(Encoder.GetInputTypeInfo(0)), Gpu);
			const int64_t Pair[] = {1, 2}, Scalar[] = {1};
			float Conditions[] = {Condition[0], Condition[1]};
			auto ConditionTensor = Ort::Value::CreateTensor<float>(Cpu, Conditions, 2, Pair, 2);
			auto CountTensor = Ort::Value::CreateTensor<float>(Cpu, &Count, 1, Scalar, 1);
			auto MoreTensor = Ort::Value::CreateTensor<float>(Cpu, &More, 1, Scalar, 1);
			Ort::IoBinding Enc(Encoder);
			Enc.BindInput("x", X.Value);
			Enc.BindInput("condition", ConditionTensor);
			Enc.BindOutput("count", CountTensor);
			Enc.BindOutput("more", MoreTensor);
			const char* Skips[] = {"e1", "e2", "e3", "mid"};
			if (Heat) for (const char* Name : Skips) Enc.BindOutput(Name, Gpu);
			if (!WaitForWork()) return false;
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_ML_Encoder);
				Encoder.Run(Ort::RunOptions{nullptr}, Enc);
			}
			const bool bContinue = !Heat || WaitForWork();
			if (Heat && bContinue)
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(PlaneDeform_ML_Decoder);
				auto Encoded = Enc.GetOutputValues();
				Ort::IoBinding Dec(Decoder);
				for (int32 I = 0; I < UE_ARRAY_COUNT(Skips); ++I) Dec.BindInput(Skips[I], Encoded[I+2]);
				HeatTensor.Bind(Heat, FTensorLayout(Decoder.GetOutputTypeInfo(0)), Gpu);
				FeatureTensor.Bind(Features, FTensorLayout(Decoder.GetOutputTypeInfo(1)), Gpu);
				Dec.BindOutput("heat", HeatTensor.Value);
				Dec.BindOutput("features", FeatureTensor.Value);
				Decoder.Run(Ort::RunOptions{nullptr}, Dec);
			}
			WaitForCompletion();
			return bContinue;
		}

		void WaitForCompletion()
		{
			ThrowIfFailed(Queue->Signal(Fence, ++FenceValue));
			// A null event waits on this worker. The graphics queue never waits on the inference queue.
			ThrowIfFailed(Fence->SetEventOnCompletion(FenceValue, nullptr));
			if (Fence->GetCompletedValue() == UINT64_MAX) throw std::runtime_error("DirectML device removed");
		}
	private:
		static void ThrowIfFailed(HRESULT Result)
		{
			if (FAILED(Result)) throw std::runtime_error(TCHAR_TO_UTF8(*FString::Printf(TEXT("D3D12 HRESULT 0x%08x"), uint32(Result))));
		}
		const OrtDmlApi& Dml;
		TRefCountPtr<ID3D12CommandQueue> Queue;
		TRefCountPtr<ID3D12Fence> Fence;
		uint64 FenceValue = 0;
		Ort::Env Env{ORT_LOGGING_LEVEL_WARNING, "PlaneDeform"};
		Ort::Session Encoder{nullptr}, Decoder{nullptr};
	};

	class FPlaneDeformInferenceModule final : public IPlaneDeformInference
	{
		void StartupModule() override
		{
			FModuleManager::Get().LoadModule(TEXT("NNERuntimeORT"));
			const FString PluginDir = IPluginManager::Get().FindPlugin(TEXT("NNERuntimeORT"))->GetBaseDir();
			FString Path = FPaths::ConvertRelativePathToFull(FPaths::Combine(PluginDir, TEXT(PREPROCESSOR_TO_STRING(ONNXRUNTIME_SHAREDLIB_PATH))));
			FPaths::MakePlatformFilename(Path);
			// NNE loaded this DLL first. Acquire our own loader reference before releasing it at shutdown.
			if (!::GetModuleHandleExW(0, *Path, &Dll)) return;
			const auto GetBase = reinterpret_cast<decltype(&OrtGetApiBase)>(FPlatformProcess::GetDllExport(Dll, TEXT("OrtGetApiBase")));
			if (GetBase) Api = GetBase()->GetApi(ORT_API_VERSION);
			if (Api) Ort::InitApi(Api);
		}
		void ShutdownModule() override
		{
			FScopeLock Guard(&Lock);
			Policy.Reset();
			if (Dll) FPlatformProcess::FreeDllHandle(Dll);
		}
		bool Run(const FString& Directory, FRHIBuffer* Input, const float (&Condition)[2], FRHIBuffer* Heat,
			FRHIBuffer* Features, float& Count, float& More, FString& Error, TFunctionRef<bool()> WaitForWork) override
		{
			FScopeLock Guard(&Lock); // A retired tile and its replacement may overlap.
			if (!Api || !IsRHID3D12() || !Input || bool(Heat) != bool(Features))
			{
				Error = TEXT("PlaneDeform inference requires D3D12, ONNX Runtime and valid tensor bindings.");
				return false;
			}
			try
			{
				if (!WaitForWork()) return false;
				if (!Policy || LoadedDirectory != Directory)
				{
					const OrtDmlApi* Dml = nullptr;
					Ort::ThrowOnError(Api->GetExecutionProviderApi("DML", ORT_API_VERSION, reinterpret_cast<const void**>(&Dml)));
					Policy = MakeUnique<FPolicy>(Directory, *Dml);
					LoadedDirectory = Directory;
					UE_LOG(LogTemp, Display, TEXT("PlaneDeform ML: encoder and decoder ready on dedicated D3D12 COMPUTE queue."));
				}
				return Policy->Evaluate(Input, Condition, Heat, Features, Count, More, WaitForWork);
			}
			catch (const std::exception& Failure)
			{
				Error = UTF8_TO_TCHAR(Failure.what());
				if (Policy)
				{
					try { Policy->WaitForCompletion(); } catch (const std::exception&) {}
				}
				return false;
			}
		}
		HMODULE Dll = nullptr;
		const OrtApi* Api = nullptr;
		FCriticalSection Lock;
		FString LoadedDirectory;
		TUniquePtr<FPolicy> Policy;
	};
}

IMPLEMENT_MODULE(FPlaneDeformInferenceModule, PlaneDeformInference)
