#include "Misc/AutomationTest.h"
#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
#include "PlaneDeformModel/PDModelPackage.h"
#include "PlaneDeformModel/PDAssemble.h"
#include "PlaneDeformModel/PDTerrain.h"
#include "PlaneDeformModel/PDRules.h"
#include "PlaneDeformModel/PDHeads.h"
#include "PlaneDeformModel/PDRollout.h"
#include "Async/Async.h"
#include "IPlaneDeformInference.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Crc.h"
#include "Dom/JsonObject.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
	/** Fixtures written by AutoregressiveSceneGen tools/export_ue_model.py (one real tile-A window and its PyTorch fp32 outputs). */
	FString FixtureFolder()
	{
		const auto Package = PlaneDeformModel::FPackage::Get();
		const TSharedPtr<FJsonObject>* Checks = nullptr;
		FString Folder;
		if (Package && Package->Manifest->TryGetObjectField(TEXT("checks"), Checks) && (*Checks)->TryGetStringField(TEXT("fixtures"), Folder)) return Folder;
		return TEXT("D:/MyProject/AITest/DataSet/AutoregressiveSceneGen/runs/ue-native-20261130/fixtures");
	}

	struct FNetworkRun
	{
		TArray<float> Input, Heat, Features;
		float Condition[2] = {0, 0}, Count = 0, More = 0;
		TArray<double> FullSeconds, EncoderSeconds, ChainedSeconds;
		TRefCountPtr<FRDGPooledBuffer> ReferenceHeat, ReferenceFeatures;
		uint32 HeatCrc = 0, FeaturesCrc = 0;
		bool bEnqueued = true;
	};

	/** One graph: upload (first time only, kept as an external buffer), encoder, optionally decoder and readbacks; blocks until the GPU is idle. */
	void RunNetwork(const TSharedPtr<PlaneDeformModel::FPackage, ESPMode::ThreadSafe>& Package, const TSharedRef<FNetworkRun>& Run,
		const TSharedRef<TRefCountPtr<FRDGPooledBuffer>>& Persistent, bool bDecoder, bool bReadback, int32 Chain = 1)
	{
		using namespace PlaneDeformModel;
		ENQUEUE_RENDER_COMMAND(PDModelNetworkTest)([Package, Run, Persistent, bDecoder, bReadback, Chain](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder Graph(RHICmdList);
			FRDGBufferRef X;
			if (!Persistent->IsValid())
			{
				X = FPackage::CreateTensor(Graph, Shape::Input, 4, TEXT("PD.X"));
				Graph.QueueBufferUpload(X, Run->Input.GetData(), Run->Input.Num()*sizeof(float), ERDGInitialDataFlags::None);
				*Persistent = Graph.ConvertToExternalBuffer(X);
			}
			else X = Graph.RegisterExternalBuffer(*Persistent);
			FRDGBufferRef Condition = FPackage::CreateTensor(Graph, 2, 4, TEXT("PD.Condition"));
			Graph.QueueBufferUpload(Condition, Run->Condition, sizeof(Run->Condition), ERDGInitialDataFlags::None);
			const uint32 Skip = Package->BytesOf(TEXT("e1")), Feature = Package->BytesOf(TEXT("features"));
			FRDGBufferRef Count = FPackage::CreateTensor(Graph, 1, 4, TEXT("PD.Count")), More = FPackage::CreateTensor(Graph, 1, 4, TEXT("PD.More"));
			FRDGBufferRef E1 = FPackage::CreateTensor(Graph, Shape::E1, Skip, TEXT("PD.E1")), E2 = FPackage::CreateTensor(Graph, Shape::E2, Skip, TEXT("PD.E2"));
			FRDGBufferRef E3 = FPackage::CreateTensor(Graph, Shape::E3, Skip, TEXT("PD.E3")), Mid = FPackage::CreateTensor(Graph, Shape::Mid, Skip, TEXT("PD.Mid"));
			for (int32 C = 0; C < Chain; ++C) Run->bEnqueued &= Package->EnqueueEncoder(Graph, X, Condition, Count, More, E1, E2, E3, Mid);
			FRDGBufferRef Heat = nullptr, Features = nullptr;
			if (bDecoder)
			{
				Heat = FPackage::CreateTensor(Graph, Shape::Heat, 4, TEXT("PD.Heat"));
				Features = FPackage::CreateTensor(Graph, Shape::Feature, Feature, TEXT("PD.Features"));
				Run->bEnqueued &= Package->EnqueueDecoder(Graph, E1, E2, E3, Mid, Heat, Features);
			}
			TUniquePtr<FRHIGPUBufferReadback> ReadCount, ReadMore, ReadHeat, ReadFeatures;
			if (bReadback)
			{
				ReadCount = MakeUnique<FRHIGPUBufferReadback>(TEXT("PD.ReadCount"));
				ReadMore = MakeUnique<FRHIGPUBufferReadback>(TEXT("PD.ReadMore"));
				ReadHeat = MakeUnique<FRHIGPUBufferReadback>(TEXT("PD.ReadHeat"));
				ReadFeatures = MakeUnique<FRHIGPUBufferReadback>(TEXT("PD.ReadFeatures"));
				AddEnqueueCopyPass(Graph, ReadCount.Get(), Count, 4);
				AddEnqueueCopyPass(Graph, ReadMore.Get(), More, 4);
				AddEnqueueCopyPass(Graph, ReadHeat.Get(), Heat, uint32(Shape::Heat*4));
				AddEnqueueCopyPass(Graph, ReadFeatures.Get(), Features, uint32(Shape::Feature*Feature));
				Graph.SetBufferAccessFinal(X, ERHIAccess::UAVCompute);
				Graph.QueueBufferExtraction(Heat, &Run->ReferenceHeat, ERHIAccess::UAVCompute);
				Graph.QueueBufferExtraction(Features, &Run->ReferenceFeatures, ERHIAccess::UAVCompute);
			}
			RHICmdList.SubmitCommandsAndFlushGPU();
			RHICmdList.BlockUntilGPUIdle();
			const double Start = FPlatformTime::Seconds();
			Graph.Execute();
			RHICmdList.SubmitCommandsAndFlushGPU();
			RHICmdList.BlockUntilGPUIdle();
			(Chain > 1 ? Run->ChainedSeconds : bDecoder ? Run->FullSeconds : Run->EncoderSeconds).Add((FPlatformTime::Seconds()-Start)/Chain);
			if (!bReadback) return;
			auto Copy = [](FRHIGPUBufferReadback& Readback, void* Target, uint32 Bytes)
			{
				if (!Readback.IsReady()) return false;
				FMemory::Memcpy(Target, Readback.Lock(Bytes), Bytes);
				Readback.Unlock();
				return true;
			};
			Run->Heat.SetNumUninitialized(Shape::Heat);
			TArray<uint8> FeatureBytes;
			FeatureBytes.SetNumUninitialized(Shape::Feature*Feature);
			Run->bEnqueued &= Copy(*ReadCount, &Run->Count, 4) && Copy(*ReadMore, &Run->More, 4)
				&& Copy(*ReadHeat, Run->Heat.GetData(), uint32(Shape::Heat*4)) && Copy(*ReadFeatures, FeatureBytes.GetData(), uint32(FeatureBytes.Num()));
			Run->Features.SetNumUninitialized(Shape::Feature);
			Run->HeatCrc = FCrc::MemCrc32(Run->Heat.GetData(), Run->Heat.Num()*sizeof(float));
			Run->FeaturesCrc = FCrc::MemCrc32(FeatureBytes.GetData(), FeatureBytes.Num());
			for (int64 I = 0; I < int64(Shape::Feature); ++I)
				Run->Features[I] = Feature == 2 ? float(reinterpret_cast<const FFloat16*>(FeatureBytes.GetData())[I]) : reinterpret_cast<const float*>(FeatureBytes.GetData())[I];
		});
		FlushRenderingCommands();
	}

	void CompareInferenceQueues(FAutomationTestBase& Test, const PlaneDeformModel::FPackage& Package, FNetworkRun& Run, FRDGPooledBuffer& Input)
	{
		ENQUEUE_RENDER_COMMAND(PDClearInferenceTestOutputs)([&](FRHICommandListImmediate& Cmd)
		{
			FRDGBuilder Graph(Cmd);
			for (auto* Pooled : {Run.ReferenceHeat.GetReference(), Run.ReferenceFeatures.GetReference()})
			{
				auto* Buffer = Graph.RegisterExternalBuffer(Pooled);
				AddClearUAVPass(Graph, Graph.CreateUAV(FRDGBufferUAVDesc(Buffer, PF_R32_UINT)), 0x7fc00000u);
				Graph.SetBufferAccessFinal(Buffer, ERHIAccess::UAVCompute);
			}
			Graph.Execute();
			Cmd.SubmitCommandsAndFlushGPU();
			Cmd.BlockUntilGPUIdle();
		});
		FlushRenderingCommands();
		float Count = 0, More = 0;
		FString Error;
		if (!Package.Inference->Run(Package.Directory, Input.GetRHI(), Run.Condition, Run.ReferenceHeat->GetRHI(),
			Run.ReferenceFeatures->GetRHI(), Count, More, Error)) { Test.AddError(Error); return; }
		Test.TestEqual(TEXT("Compute queue count matches graphics queue"), Count, Run.Count);
		Test.TestEqual(TEXT("Compute queue continue logit matches graphics queue"), More, Run.More);
		uint32 HeatCrc = 0, FeaturesCrc = 0;
		ENQUEUE_RENDER_COMMAND(PDCompareInferenceTestOutputs)([&](FRHICommandListImmediate& Cmd)
		{
			FRDGBuilder Graph(Cmd);
			auto Hash = [](FRHIGPUBufferReadback& Staging, uint32 Bytes)
			{
				const uint32 Crc = FCrc::MemCrc32(Staging.Lock(Bytes), Bytes);
				Staging.Unlock();
				return Crc;
			};
			const uint32 HeatBytes = PlaneDeformModel::Shape::Heat*4;
			const uint32 FeatureBytes = PlaneDeformModel::Shape::Feature*Package.BytesOf(TEXT("features"));
			FRHIGPUBufferReadback Heat(TEXT("PD.CompareHeat")), Features(TEXT("PD.CompareFeatures"));
			AddEnqueueCopyPass(Graph, &Heat, Graph.RegisterExternalBuffer(Run.ReferenceHeat), HeatBytes);
			AddEnqueueCopyPass(Graph, &Features, Graph.RegisterExternalBuffer(Run.ReferenceFeatures), FeatureBytes);
			Graph.Execute();
			Cmd.SubmitCommandsAndFlushGPU();
			Cmd.BlockUntilGPUIdle();
			HeatCrc = Hash(Heat, HeatBytes);
			FeaturesCrc = Hash(Features, FeatureBytes);
		});
		FlushRenderingCommands();
		Test.TestEqual(TEXT("All heat logits match across GPU queues"), HeatCrc, Run.HeatCrc);
		Test.TestEqual(TEXT("All feature values match across GPU queues"), FeaturesCrc, Run.FeaturesCrc);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelNetwork, "PCGPlugins.MLScatter.Model.Network", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelNetwork::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	if (!Package->LoadReferenceNetworks(Error)) { AddError(Error); return false; }
	TestTrue(TEXT("Head weights are in the container"), Package->Find(TEXT("policy/pose.0.weight")) != nullptr && Package->Find(TEXT("critic/set_head.4.weight")) != nullptr);

	FString Text;
	TArray64<uint8> InputBytes, HeatBytes;
	if (!FFileHelper::LoadFileToString(Text, *FPaths::Combine(FixtureFolder(), TEXT("window.json")))
		|| !FFileHelper::LoadFileToArray(InputBytes, *FPaths::Combine(FixtureFolder(), TEXT("window_input.f32")))
		|| !FFileHelper::LoadFileToArray(HeatBytes, *FPaths::Combine(FixtureFolder(), TEXT("window_heat.f32"))))
	{
		AddWarning(TEXT("Network fixtures are missing; run tools/export_ue_model.py"));
		return true;
	}
	TSharedPtr<FJsonObject> Fixture;
	if (!TestTrue(TEXT("Fixture JSON parses"), FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Fixture) && Fixture.IsValid())) return false;
	if (!TestEqual(TEXT("Fixture input size"), InputBytes.Num(), int64(Shape::Input*4)) || !TestEqual(TEXT("Fixture heat size"), HeatBytes.Num(), int64(Shape::Heat*4))) return false;

	const TSharedRef<FNetworkRun> Run = MakeShared<FNetworkRun>();
	Run->Input.SetNumUninitialized(Shape::Input);
	FMemory::Memcpy(Run->Input.GetData(), InputBytes.GetData(), InputBytes.Num());
	const TArray<TSharedPtr<FJsonValue>> Condition = Fixture->GetArrayField(TEXT("condition"));
	Run->Condition[0] = float(Condition[0]->AsNumber());
	Run->Condition[1] = float(Condition[1]->AsNumber());
	const TSharedRef<TRefCountPtr<FRDGPooledBuffer>> Persistent = MakeShared<TRefCountPtr<FRDGPooledBuffer>>();

	RunNetwork(Package, Run, Persistent, true, true);
	if (!TestTrue(TEXT("NNE enqueues and readbacks succeed"), Run->bEnqueued)) return false;
	CompareInferenceQueues(*this, *Package, *Run, **Persistent);
	for (int32 I = 0; I < 5; ++I) RunNetwork(Package, Run, Persistent, true, false);
	for (int32 I = 0; I < 5; ++I) RunNetwork(Package, Run, Persistent, false, false);
	for (int32 I = 0; I < 3; ++I) RunNetwork(Package, Run, Persistent, false, false, 8);

	const float* Expected = reinterpret_cast<const float*>(HeatBytes.GetData());
	float HeatError = 0;
	int64 Argmax = 0;
	for (int64 I = 0; I < int64(Shape::Heat); ++I)
	{
		HeatError = FMath::Max(HeatError, FMath::Abs(Run->Heat[I]-Expected[I]));
		if (Run->Heat[I] > Run->Heat[Argmax]) Argmax = I;
	}
	float FeatureError = 0;
	const TArray<TSharedPtr<FJsonValue>> Voxels = Fixture->GetArrayField(TEXT("feature_probe_voxels")), Probes = Fixture->GetArrayField(TEXT("feature_probes"));
	for (int32 P = 0; P < Voxels.Num(); ++P)
	{
		const TArray<TSharedPtr<FJsonValue>> Row = Probes[P]->AsArray();
		const int64 Voxel = int64(Voxels[P]->AsNumber());
		for (int32 C = 0; C < Shape::Features; ++C) FeatureError = FMath::Max(FeatureError, FMath::Abs(Run->Features[C*int64(Shape::Voxels)+Voxel]-float(Row[C]->AsNumber())));
	}
	const float CountError = FMath::Abs(Run->Count-float(Fixture->GetNumberField(TEXT("count"))));
	const float MoreError = FMath::Abs(Run->More-float(Fixture->GetNumberField(TEXT("more"))));
	auto Median = [](TArray<double> V) { V.Sort(); return V.Num() ? V[V.Num()/2] : 0.0; };
	AddInfo(FString::Printf(TEXT("DirectML (%s) vs PyTorch fp32: count %.5f, more %.5f, heat max %.5f, feature probes max %.5f, heat argmax %lld (expected %lld)"),
		Package->BytesOf(TEXT("features")) == 2 ? TEXT("fp16") : TEXT("fp32"), CountError, MoreError, HeatError, FeatureError, Argmax, int64(Fixture->GetNumberField(TEXT("heat_argmax")))));
	AddInfo(FString::Printf(TEXT("Per window: encoder + decoder %.1f ms, encoder only %.1f ms (median of 5, GPU idle before and after); 8 encoders in one graph %.1f ms each"),
		1e3*Median(Run->FullSeconds), 1e3*Median(Run->EncoderSeconds), 1e3*Median(Run->ChainedSeconds)));
	// Tolerances cover the fp16 export (measured with onnxruntime-directml: count 0.002, heat maximum 0.007).
	TestTrue(TEXT("Count head matches PyTorch"), CountError < .05f);
	TestTrue(TEXT("Continue head matches PyTorch"), MoreError < .05f);
	TestTrue(TEXT("Heat matches PyTorch"), HeatError < .5f);
	TestTrue(TEXT("Features match PyTorch"), FeatureError < .5f);
	TestEqual(TEXT("Most likely voxel and class match PyTorch"), Argmax, int64(Fixture->GetNumberField(TEXT("heat_argmax"))));
	return true;
}

namespace
{
	/** window.json and the tile field it names; false (with a warning) when the fixtures are missing. */
	bool LoadFixture(FAutomationTestBase& Test, TSharedPtr<FJsonObject>& Fixture, TArray<float>& Field)
	{
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *FPaths::Combine(FixtureFolder(), TEXT("window.json"))))
		{
			Test.AddWarning(TEXT("Fixtures are missing; run tools/export_ue_model.py"));
			return false;
		}
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Fixture) || !Fixture.IsValid()) return false;
		TArray64<uint8> Bytes;
		if (!FFileHelper::LoadFileToArray(Bytes, *Fixture->GetStringField(TEXT("field")))) return false;
		Field.SetNumUninitialized(Bytes.Num()/4);
		FMemory::Memcpy(Field.GetData(), Bytes.GetData(), Field.Num()*4);
		return true;
	}

	TArray<float> LoadFloats(const TCHAR* Name)
	{
		TArray64<uint8> Bytes;
		TArray<float> Out;
		FString File = FPaths::Combine(FixtureFolder(), Name);
		// The November policy export omitted the two geometric gate recordings for this same tile.
		if (!FPaths::FileExists(File)) File = FPaths::Combine(IPluginManager::Get().FindPlugin(TEXT("PCGPlugins"))->GetBaseDir(), TEXT("Tests/MLScatter"), Name);
		if (FFileHelper::LoadFileToArray(Bytes, *File))
		{
			Out.SetNumUninitialized(Bytes.Num()/4);
			FMemory::Memcpy(Out.GetData(), Bytes.GetData(), Out.Num()*4);
		}
		return Out;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelTerrain, "PCGPlugins.MLScatter.Model.Terrain", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelTerrain::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	TSharedPtr<FJsonObject> Fixture;
	TArray<float> Field;
	if (!LoadFixture(*this, Fixture, Field)) return true;
	FTileTerrain Terrain;
	FString Error;
	if (!TestTrue(FString::Printf(TEXT("Terrain builds (%s)"), *Error), Terrain.Build(Field, int32(Fixture->GetNumberField(TEXT("extent"))), 256, Error))) return false;
	const TArray<TSharedPtr<FJsonValue>> Origin = Fixture->GetArrayField(TEXT("world_origin")), ShapeJson = Fixture->GetArrayField(TEXT("world_shape"));
	TestEqual(TEXT("Grid origin"), FVector(Terrain.Origin), FVector(Origin[0]->AsNumber(), Origin[1]->AsNumber(), Origin[2]->AsNumber()));
	TestEqual(TEXT("Grid shape"), Terrain.Shape, FIntVector(int32(ShapeJson[0]->AsNumber()), int32(ShapeJson[1]->AsNumber()), int32(ShapeJson[2]->AsNumber())));
	const TArray<TSharedPtr<FJsonValue>> Windows = Fixture->GetArrayField(TEXT("windows"));
	if (TestEqual(TEXT("Window count"), Terrain.Windows.Num(), Windows.Num()))
		for (int32 W = 0; W < Windows.Num(); ++W)
		{
			const TArray<TSharedPtr<FJsonValue>> Lo = Windows[W]->AsArray();
			TestEqual(FString::Printf(TEXT("Window %d"), W), Terrain.Windows[W], FIntVector(int32(Lo[0]->AsNumber()), int32(Lo[1]->AsNumber()), int32(Lo[2]->AsNumber())));
		}
	const TArray<float> Expected = LoadFloats(TEXT("terrain_world.f32"));
	const int32 Columns = Terrain.Shape.X*Terrain.Shape.Y;
	if (!TestEqual(TEXT("Terrain fixture size (height, normal xyz, slope, rel32, rel128, curvature)"), Expected.Num(), 8*Columns)) return false;
	const TCHAR* Names[] = {TEXT("height"), TEXT("normal x"), TEXT("normal y"), TEXT("normal z"), TEXT("slope"), TEXT("rel32"), TEXT("rel128"), TEXT("curvature")};
	FString Report;
	for (int32 C = 0; C < 8; ++C)
	{
		float MaxError = 0;
		for (int32 I = 0; I < Columns; ++I)
		{
			const FVector4f& V = C < 4 ? Terrain.Columns0[I] : Terrain.Columns1[I];
			MaxError = FMath::Max(MaxError, FMath::Abs(V[C%4]-Expected[C*Columns+I]));
		}
		Report += FString::Printf(TEXT(" %s %.2e"), Names[C], MaxError);
		TestTrue(FString::Printf(TEXT("%s matches the Python grid"), Names[C]), MaxError < 2e-3f);
	}
	AddInfo(TEXT("Terrain max abs differences:")+Report);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelAssemble, "PCGPlugins.MLScatter.Model.Assemble", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelAssemble::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	TSharedPtr<FJsonObject> Fixture;
	TArray<float> Field;
	if (!LoadFixture(*this, Fixture, Field)) return true;
	const TSharedRef<FTileTerrain> Terrain = MakeShared<FTileTerrain>();
	if (!TestTrue(TEXT("Terrain builds"), Terrain->Build(Field, int32(Fixture->GetNumberField(TEXT("extent"))), 256, Error))) return false;
	TArray<FRow> Rows;
	for (const TSharedPtr<FJsonValue>& Value : Fixture->GetArrayField(TEXT("rows")))
	{
		const TSharedPtr<FJsonObject> R = Value->AsObject();
		const TArray<TSharedPtr<FJsonValue>> Pos = R->GetArrayField(TEXT("pos")), Quat = R->GetArrayField(TEXT("quat"));
		Rows.Add(MakeRow(FVector3d(Pos[0]->AsNumber(), Pos[1]->AsNumber(), Pos[2]->AsNumber()),
			FQuat4d(Quat[0]->AsNumber(), Quat[1]->AsNumber(), Quat[2]->AsNumber(), Quat[3]->AsNumber()), int32(R->GetNumberField(TEXT("geo"))), int32(R->GetNumberField(TEXT("cls")))));
	}
	const TArray<TSharedPtr<FJsonValue>> LoJson = Fixture->GetArrayField(TEXT("lo"));
	const FIntVector Lo(int32(LoJson[0]->AsNumber()), int32(LoJson[1]->AsNumber()), int32(LoJson[2]->AsNumber()));
	const TArray<float> Expected = LoadFloats(TEXT("window_input.f32"));
	if (!TestEqual(TEXT("Input fixture size"), int64(Expected.Num()), int64(Shape::Input))) return false;

	struct FResult { TArray<float> Got; TArray<double> Seconds; bool bReady = false; };
	const TSharedRef<FResult> Result = MakeShared<FResult>();
	for (int32 Run = 0; Run < 4; ++Run)
	{
		const bool bRead = Run == 0;
		ENQUEUE_RENDER_COMMAND(PDModelAssembleTest)([Package, Terrain, Rows, Lo, Result, bRead](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder Graph(RHICmdList);
			const FTerrainBuffers TerrainBuffers = UploadTerrain(Graph, *Terrain);
			FRDGBufferRef RowBuffer = CreateStructuredBuffer(Graph, TEXT("PD.TestRows"), Rows);
			FRDGBufferRef Output = FPackage::CreateTensor(Graph, Shape::Input, 4, TEXT("PD.TestInput"));
			RHICmdList.SubmitCommandsAndFlushGPU();
			RHICmdList.BlockUntilGPUIdle();
			AddAssemblePasses(Graph, *Package, *Terrain, TerrainBuffers, RowBuffer, Rows.Num(), Lo, Output);
			TUniquePtr<FRHIGPUBufferReadback> Readback;
			if (bRead)
			{
				Readback = MakeUnique<FRHIGPUBufferReadback>(TEXT("PD.TestInputReadback"));
				AddEnqueueCopyPass(Graph, Readback.Get(), Output, uint32(Shape::Input*4));
			}
			const double Start = FPlatformTime::Seconds();
			Graph.Execute();
			RHICmdList.SubmitCommandsAndFlushGPU();
			RHICmdList.BlockUntilGPUIdle();
			Result->Seconds.Add(FPlatformTime::Seconds()-Start);
			if (Readback && Readback->IsReady())
			{
				Result->Got.SetNumUninitialized(Shape::Input);
				FMemory::Memcpy(Result->Got.GetData(), Readback->Lock(Shape::Input*4), Shape::Input*4);
				Readback->Unlock();
				Result->bReady = true;
			}
		});
		FlushRenderingCommands();
	}
	if (!TestTrue(TEXT("Assembly readback completes"), Result->bReady)) return false;

	const int64 N = int64(Shape::Voxels);
	const float* E = Expected.GetData();
	const float* G = Result->Got.GetData();
	float TerrainError = 0;
	for (int64 I = 0; I < 9*N; ++I) TerrainError = FMath::Max(TerrainError, FMath::Abs(G[I]-E[I]));
	int64 StampExpected = 0, StampDiffer = 0, SolidExpected = 0, SolidDiffer = 0, FlowExpected = 0, FlowSupportDiffer = 0, Forbidden = 0, FlowBoth = 0;
	double FlowError = 0;
	for (int64 I = 0; I < N; ++I)
	{
		for (int32 C = 10; C < 20; ++C)
		{
			const bool A = E[C*N+I] > .5f, B = G[C*N+I] > .5f;
			StampExpected += A;
			StampDiffer += A != B;
		}
		const bool SA = E[9*N+I] > .5f, SB = G[9*N+I] > .5f;
		SolidExpected += SA;
		SolidDiffer += SA != SB;
		const bool FA = E[26*N+I] > 0, FB = G[26*N+I] > 0;
		FlowExpected += FA;
		FlowSupportDiffer += FA != FB;
		if (FA && FB)
		{
			++FlowBoth;
			for (int32 C = 20; C < 27; ++C) FlowError += FMath::Abs(G[C*N+I]-E[C*N+I]);
		}
		Forbidden += G[27*N+I] != 0;
	}
	const double FlowMean = FlowBoth ? FlowError/(7.0*FlowBoth) : 0;
	auto Median = [](TArray<double> V) { V.Sort(); return V.Num() ? V[V.Num()/2] : 0.0; };
	AddInfo(FString::Printf(TEXT("Assembly vs Python: terrain max %.2e; class voxels %lld, differing %lld; solid %lld, differing %lld; flow voxels %lld, support differing %lld, mean abs %.4f; %.2f ms per crop (%d rows)"),
		TerrainError, StampExpected, StampDiffer, SolidExpected, SolidDiffer, FlowExpected, FlowSupportDiffer, FlowMean, 1e3*Median(Result->Seconds), Rows.Num()));
	TestTrue(TEXT("Terrain channels match"), TerrainError < 2e-3f);
	TestTrue(TEXT("Class surfaces match (under 0.5% of voxels differ)"), StampExpected > 0 && StampDiffer < StampExpected/200);
	TestTrue(TEXT("Solid matches (under 1% of voxels differ)"), SolidExpected > 0 && SolidDiffer < SolidExpected/100);
	TestTrue(TEXT("Flow support matches (under 1% of voxels differ)"), FlowExpected > 0 && FlowSupportDiffer < FlowExpected/100);
	TestTrue(TEXT("Flow values match (mean abs under 0.01)"), FlowMean < .01);
	TestEqual(TEXT("Forbidden channel is empty"), Forbidden, int64(0));
	return true;
}

namespace
{
	/** Rows [n, Width] of a fixture written as float32: the first 12 values of each row are a PDRow's rotation rows and translation. */
	PlaneDeformModel::FRow FixtureRow(const float* V, int32 Geo, int32 Flags)
	{
		PlaneDeformModel::FRow Row;
		Row.R0 = FVector4f(V[0], V[1], V[2], V[3]);
		Row.R1 = FVector4f(V[4], V[5], V[6], V[7]);
		Row.R2 = FVector4f(V[8], V[9], V[10], V[11]);
		Row.Info = FIntVector4(Geo, 0, Flags, 0);
		return Row;
	}

	/** Runs Body(Graph, State, Poses, Gates) in one graph on a fresh rule state of the fixture tile and reads Gates back. */
	bool RunRules(const TSharedPtr<PlaneDeformModel::FPackage, ESPMode::ThreadSafe>& Package, const TSharedRef<PlaneDeformModel::FTileRules>& Rules,
		const TArray<PlaneDeformModel::FRow>& Rows, TFunction<void(FRDGBuilder&, PlaneDeformModel::FRuleState&, FRDGBufferRef, FRDGBufferRef)> Body,
		TArray<PlaneDeformModel::FGate>& Out, double& Seconds)
	{
		using namespace PlaneDeformModel;
		struct FResult { TArray<FGate> Gates; double Seconds = 0; bool bReady = false; };
		const TSharedRef<FResult> Result = MakeShared<FResult>();
		ENQUEUE_RENDER_COMMAND(PDModelRulesTest)([Package, Rules, Rows, Body, Result](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder Graph(RHICmdList);
			FRuleState State;
			State.Create(Graph, *Rules);
			FRDGBufferRef Poses = CreateStructuredBuffer(Graph, TEXT("PD.TestPoses"), Rows);
			FRDGBufferRef Gates = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), Rows.Num()), TEXT("PD.TestGates"));
			RHICmdList.SubmitCommandsAndFlushGPU();
			RHICmdList.BlockUntilGPUIdle();
			Body(Graph, State, Poses, Gates);
			FRHIGPUBufferReadback Readback(TEXT("PD.TestGatesReadback"));
			AddEnqueueCopyPass(Graph, &Readback, Gates, Rows.Num()*sizeof(FGate));
			const double Start = FPlatformTime::Seconds();
			Graph.Execute();
			RHICmdList.SubmitCommandsAndFlushGPU();
			RHICmdList.BlockUntilGPUIdle();
			Result->Seconds = FPlatformTime::Seconds()-Start;
			if (!Readback.IsReady()) return;
			Result->Gates.SetNumUninitialized(Rows.Num());
			FMemory::Memcpy(Result->Gates.GetData(), Readback.Lock(Rows.Num()*sizeof(FGate)), Rows.Num()*sizeof(FGate));
			Readback.Unlock();
			Result->bReady = true;
		});
		FlushRenderingCommands();
		Out = Result->Gates;
		Seconds = Result->Seconds;
		return Result->bReady;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDCoveredPointSampling, "PCGPlugins.MLScatter.Model.CoveredPointSampling", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDCoveredPointSampling::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	TSharedPtr<FJsonObject> Fixture;
	TArray<float> Field;
	if (!TestTrue(TEXT("Density benchmark requires the real terrain fixture"), LoadFixture(*this, Fixture, Field))) return false;
	FTileTerrain Terrain;
	if (!TestTrue(TEXT("Terrain builds"), Terrain.Build(Field, int32(Fixture->GetNumberField(TEXT("extent"))), 256, Error))) return false;
	const TSharedRef<FTileRules> Rules = MakeShared<FTileRules>();
	Rules->Build(Terrain);
	const TArray<float> Data = LoadFloats(TEXT("gates_per_rock.f32"));
	TArray<FRow> Rows;
	TArray<int32> Source;
	int32 PerGeo[10] = {};
	// Deterministic permutation and a quota per mesh: include both sides of the old horizontal gate, after other gates.
	const int32 N = Data.Num()/20;
	for (int32 J = 0; J < N; ++J)
	{
		const int32 I = (J*1543)%FMath::Max(N, 1), Geo = int32(Data[I*20+12]), Status = int32(Data[I*20+14]);
		if (Geo < 0 || Geo >= 10 || PerGeo[Geo] >= 24 || (Status != 0 && Status != 4)) continue;
		Rows.Add(FixtureRow(&Data[I*20], Geo, 1));
		Source.Add(I);
		++PerGeo[Geo];
	}
	if (!TestTrue(TEXT("At least 80 real candidate poses"), Rows.Num() >= 80)) return false;
	const int32 RealCount = Rows.Num();
	// A disjoint footprint and a rock completely below the terrain must launch no horizontal rays and fail the gate.
	FRow Outside = Rows[0], Below = Rows[0];
	Outside.R0.W += 2000;
	Below.R2.W -= 2000;
	Rows.Add(Outside); Rows.Add(Below);
	struct FMode { float Spacing = 0; TArray<double> Seconds; TArray<FGate> Gates; TArray<FIntPoint> Rays; };
	struct FResult { TArray<FMode> Modes; bool bReady = true; };
	const TSharedRef<FResult> Result = MakeShared<FResult>();
	for (float Spacing : {.125f, .25f, .5f, .75f, 1.f, 1.5f, 2.f, 3.f, 4.f, 0.f}) Result->Modes.AddDefaulted_GetRef().Spacing = Spacing;
	ENQUEUE_RENDER_COMMAND(PDCoveredPointSamplingTest)([Package, Rules, Rows, Result](FRHICommandListImmediate& RHICmdList)
	{
		FRuleState State;
		TRefCountPtr<FRDGPooledBuffer> Poses, Gates, Counts;
		{
			FRDGBuilder Graph(RHICmdList);
			State.Create(Graph, *Rules);
			Poses = Graph.ConvertToExternalBuffer(CreateStructuredBuffer(Graph, TEXT("PD.Sampling.Poses"), Rows));
			Gates = Graph.ConvertToExternalBuffer(Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), Rows.Num()), TEXT("PD.Sampling.Gates")));
			Counts = Graph.ConvertToExternalBuffer(Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FIntPoint), Rows.Num()), TEXT("PD.Sampling.Counts")));
			Graph.Execute();
			RHICmdList.SubmitCommandsAndFlushGPU();
			RHICmdList.BlockUntilGPUIdle();
		}
		// Warm every mode, then use three alternating-order repetitions. Terrain / mesh uploads are outside the timing.
		for (int32 Repeat = 0; Repeat < 4; ++Repeat)
			for (int32 Order = 0; Order < Result->Modes.Num(); ++Order)
			{
				FMode& Mode = Result->Modes[Repeat%2 == 0 ? Order : Result->Modes.Num()-1-Order];
				double Seconds = 0;
				for (int32 First = 0; First < Rows.Num(); First += 32)
				{
					const int32 Count = FMath::Min(First+32, Rows.Num());
					FRDGBuilder Graph(RHICmdList);
					FRDGBufferRef PoseBuffer = Graph.RegisterExternalBuffer(Poses), GateBuffer = Graph.RegisterExternalBuffer(Gates);
					FRDGBufferRef CountBuffer = Graph.RegisterExternalBuffer(Counts);
					FGateSettings Settings;
					Settings.DeformationLimit = -1;
					Settings.HorizontalCap = Mode.Spacing > 0 ? -1.f : 4.f;
					AddPerRockGates(Graph, *Package, State, PoseBuffer, First, Count, GateBuffer, Settings);
					if (Mode.Spacing > 0)
					{
						Settings.HorizontalCap = 4;
						AddCoveredPointProbe(Graph, *Package, State, PoseBuffer, First, Count, GateBuffer, Settings, Rows, Mode.Spacing, CountBuffer);
					}
					else AddClearUAVPass(Graph, Graph.CreateUAV(CountBuffer), 0u);
					FRHIGPUBufferReadback ReadGates(TEXT("PD.Sampling.ReadGates")), ReadCounts(TEXT("PD.Sampling.ReadCounts"));
					const bool bLast = Count == Rows.Num();
					if (bLast)
					{
						AddEnqueueCopyPass(Graph, &ReadGates, GateBuffer, Rows.Num()*sizeof(FGate));
						AddEnqueueCopyPass(Graph, &ReadCounts, CountBuffer, Rows.Num()*sizeof(FIntPoint));
					}
					const double Start = FPlatformTime::Seconds();
					Graph.Execute();
					RHICmdList.SubmitCommandsAndFlushGPU();
					RHICmdList.BlockUntilGPUIdle();
					Seconds += FPlatformTime::Seconds()-Start;
					if (!bLast) continue;
					if (!ReadGates.IsReady() || !ReadCounts.IsReady()) { Result->bReady = false; continue; }
					Mode.Gates.SetNumUninitialized(Rows.Num());
					Mode.Rays.SetNumUninitialized(Rows.Num());
					FMemory::Memcpy(Mode.Gates.GetData(), ReadGates.Lock(Rows.Num()*sizeof(FGate)), Rows.Num()*sizeof(FGate));
					ReadGates.Unlock();
					FMemory::Memcpy(Mode.Rays.GetData(), ReadCounts.Lock(Rows.Num()*sizeof(FIntPoint)), Rows.Num()*sizeof(FIntPoint));
					ReadCounts.Unlock();
				}
				if (Repeat > 0) Mode.Seconds.Add(Seconds);
			}
	});
	FlushRenderingCommands();
	if (!TestTrue(TEXT("All sampling readbacks complete"), Result->bReady)) return false;
	const FMode& Reference = Result->Modes[0];
	TSharedRef<FJsonObject> Report = MakeShared<FJsonObject>();
	Report->SetNumberField(TEXT("real_candidates"), RealCount);
	Report->SetNumberField(TEXT("reference_spacing_m"), Reference.Spacing);
	Report->SetStringField(TEXT("fixture"), FixtureFolder());
	Report->SetStringField(TEXT("timing"), TEXT("Median of 3 warmed graph execution + GPU wait timings, persistent terrain/poses; includes roof raster, excludes initial uploads. Other GPU workloads may affect wall time."));
	TArray<TSharedPtr<FJsonValue>> Modes;
	for (FMode& Mode : Result->Modes)
	{
		Mode.Seconds.Sort();
		TArray<double> Errors;
		int32 Mismatch = 0, Unsafe = 0, Missing = 0;
		int64 Rays = 0;
		TArray<TSharedPtr<FJsonValue>> Records;
		for (int32 I = 0; I < RealCount; ++I)
		{
			const FGate& A = Reference.Gates[I];
			const FGate& B = Mode.Gates[I];
			const double Expected = A.HorizontalHits > 0 ? A.HorizontalSum/A.HorizontalHits : -1;
			const double Got = B.HorizontalHits > 0 ? B.HorizontalSum/B.HorizontalHits : -1;
			if (Expected >= 0 && Got >= 0) Errors.Add(FMath::Abs(Expected-Got));
			if ((Expected >= 0) != (Got >= 0)) ++Missing;
			for (double Cap : {2., 4., 8.})
			{
				const bool PassA = Expected >= 0 && Expected <= Cap+.0001, PassB = Got >= 0 && Got <= Cap+.0001;
				Mismatch += PassA != PassB;
				Unsafe += PassB && (Expected < 0 || Expected > Cap+.1);
			}
			Rays += Mode.Rays[I].X;
			TSharedRef<FJsonObject> Row = MakeShared<FJsonObject>();
			Row->SetNumberField(TEXT("source"), Source[I]); Row->SetNumberField(TEXT("geo"), Rows[I].Info.X);
			Row->SetNumberField(TEXT("distance_m"), Got); Row->SetNumberField(TEXT("hits"), B.HorizontalHits);
			Row->SetNumberField(TEXT("rays"), Mode.Rays[I].X);
			Row->SetNumberField(TEXT("legacy_validation_m"), B.ValidationHits > 0 ? B.ValidationSum/B.ValidationHits : -1);
			Records.Add(MakeShared<FJsonValueObject>(Row));
		}
		Errors.Sort();
		double Sum = 0;
		for (double V : Errors) Sum += V;
		const double Mean = Errors.Num() ? Sum/Errors.Num() : 0, P95 = Errors.Num() ? Errors[FMath::Min(Errors.Num()-1, FMath::FloorToInt(Errors.Num()*.95))] : 0;
		const double Ms = Mode.Seconds[Mode.Seconds.Num()/2]*1000;
		AddInfo(FString::Printf(TEXT("Covered probe %.3f m: %.2f ms, %lld rays, mean/p95 error %.4f/%.4f m, %d/%d decisions differ (caps 2/4/8), %d unsafe accepts >0.1 m, %d empty/nonempty mismatches"),
			Mode.Spacing, Ms, Rays, Mean, P95, Mismatch, RealCount*3, Unsafe, Missing));
		if (Mode.Spacing > 0)
		{
			for (int32 I = RealCount; I < Rows.Num(); ++I)
			{
				TestEqual(TEXT("Uncovered sample set launches zero rays"), Mode.Rays[I].X, 0);
				TestEqual(TEXT("Empty covered sample set fails the distance gate"), Mode.Gates[I].Status, int32(EGateStatus::Horizontal));
			}
		}
		TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetNumberField(TEXT("spacing_m"), Mode.Spacing); Entry->SetNumberField(TEXT("median_ms"), Ms);
		Entry->SetNumberField(TEXT("rays"), double(Rays)); Entry->SetNumberField(TEXT("mean_error_m"), Mean);
		Entry->SetNumberField(TEXT("p95_error_m"), P95); Entry->SetNumberField(TEXT("decision_mismatches"), Mismatch);
		Entry->SetNumberField(TEXT("unsafe_accepts"), Unsafe); Entry->SetNumberField(TEXT("missing_mismatches"), Missing);
		TArray<TSharedPtr<FJsonValue>> Times;
		for (double V : Mode.Seconds) Times.Add(MakeShared<FJsonValueNumber>(V*1000));
		Entry->SetArrayField(TEXT("times_ms"), Times); Entry->SetArrayField(TEXT("candidates"), Records);
		Modes.Add(MakeShared<FJsonValueObject>(Entry));
	}
	Report->SetArrayField(TEXT("modes"), Modes);
	FString Json;
	FJsonSerializer::Serialize(Report, TJsonWriterFactory<>::Create(&Json));
	const FString Destination = FPaths::ProjectSavedDir()/TEXT("PlaneDeformSampling/density-benchmark.json");
	IFileManager::Get().MakeDirectory(*FPaths::GetPath(Destination), true);
	TestTrue(TEXT("Density report saved"), FFileHelper::SaveStringToFile(Json, *Destination));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelRules, "PCGPlugins.MLScatter.Model.PerRockGates", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelRules::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	TSharedPtr<FJsonObject> Fixture;
	TArray<float> Field;
	if (!LoadFixture(*this, Fixture, Field)) return true;
	FTileTerrain Terrain;
	if (!TestTrue(TEXT("Terrain builds"), Terrain.Build(Field, 384, 256, Error))) return false;
	const TSharedRef<FTileRules> Rules = MakeShared<FTileRules>();
	Rules->Build(Terrain);
	const TArray<float> Data = LoadFloats(TEXT("gates_per_rock.f32"));
	const int32 Width = 20, N = Data.Num()/Width;
	if (!TestTrue(TEXT("Per-rock gate fixture present"), N > 0)) return false;
	TArray<FRow> Rows;
	for (int32 I = 0; I < N; ++I) Rows.Add(FixtureRow(&Data[I*Width], int32(Data[I*Width+12]), Data[I*Width+13] == 0 ? 1 : 0));
	TArray<FGate> Gates;
	double Seconds = 0;
	const bool bReady = RunRules(Package, Rules, Rows, [Package, N](FRDGBuilder& Graph, FRuleState& State, FRDGBufferRef Poses, FRDGBufferRef Out)
	{
		AddPerRockGates(Graph, *Package, State, Poses, 0, N, Out, FGateSettings());
	}, Gates, Seconds);
	if (!TestTrue(TEXT("Gate readback completes"), bReady)) return false;
	int32 Agree = 0, Confusion[5][5] = {};
	double DeformationError = 0, HorizontalError = 0;
	int32 DeformationCount = 0, HorizontalCount = 0;
	for (int32 I = 0; I < N; ++I)
	{
		const float* E = &Data[I*Width+14];
		const int32 Expected = int32(E[0]), Got = Gates[I].Status;
		Agree += Expected == Got;
		if (Expected >= 0 && Expected < 5 && Got >= 0 && Got < 5) ++Confusion[Expected][Got];
		if (FMath::IsFinite(E[1]) && Gates[I].Deformation >= 0) { DeformationError += FMath::Abs(E[1]-Gates[I].Deformation); ++DeformationCount; }
		if (E[3] > 0 && Gates[I].HorizontalHits > 0) { HorizontalError += FMath::Abs(E[2]/E[3]-Gates[I].HorizontalSum/Gates[I].HorizontalHits); ++HorizontalCount; }
	}
	FString Matrix;
	for (int32 A = 0; A < 5; ++A) Matrix += FString::Printf(TEXT(" [%d %d %d %d %d]"), Confusion[A][0], Confusion[A][1], Confusion[A][2], Confusion[A][3], Confusion[A][4]);
	AddInfo(FString::Printf(TEXT("Per-rock gates vs Python: %d / %d agree (rows Python, columns RDG:%s); mean |deformation| diff %.4f m over %d, mean |horizontal| diff %.4f m over %d; %.1f ms for %d candidates"),
		Agree, N, *Matrix, DeformationCount ? DeformationError/DeformationCount : 0.0, DeformationCount, HorizontalCount ? HorizontalError/HorizontalCount : 0.0, HorizontalCount, 1e3*Seconds, N));
	TestTrue(TEXT("At least 98% of the per-rock decisions agree"), Agree*100 >= N*98);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelScene, "PCGPlugins.MLScatter.Model.SceneGates", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelScene::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	TSharedPtr<FJsonObject> Fixture;
	TArray<float> Field;
	if (!LoadFixture(*this, Fixture, Field)) return true;
	FTileTerrain Terrain;
	if (!TestTrue(TEXT("Terrain builds"), Terrain.Build(Field, 384, 256, Error))) return false;
	const TSharedRef<FTileRules> Rules = MakeShared<FTileRules>();
	Rules->Build(Terrain);
	const TArray<float> Data = LoadFloats(TEXT("gates_scene.f32"));
	const int32 Width = 20, N = Data.Num()/Width;
	if (!TestTrue(TEXT("Scene fixture present"), N > 0)) return false;
	TArray<FRow> Rows;
	TArray<bool> IsAdd;
	for (int32 I = 0; I < N; ++I)
	{
		IsAdd.Add(Data[I*Width] != 0);
		Rows.Add(FixtureRow(&Data[I*Width+1], int32(Data[I*Width+13]), 1));
	}
	TArray<FGate> Gates;
	double Seconds = 0;
	const bool bReady = RunRules(Package, Rules, Rows, [Package, N, IsAdd, Rows](FRDGBuilder& Graph, FRuleState& State, FRDGBufferRef Poses, FRDGBufferRef Out)
	{
		FGateSettings Context;
		Context.DeformationLimit = Context.HorizontalCap = -1;
		AddPerRockGates(Graph, *Package, State, Poses, 0, N, Out, Context);          // every row passes (initial-row flag): status Pass
		for (int32 I = 0; I < N;)
		{
			if (IsAdd[I])
			{
				AddSceneAdd(Graph, *Package, State, Poses, I, I+1, Rows);
				++I;
				continue;
			}
			int32 End = I;
			while (End < N && !IsAdd[End]) ++End;
			AddSceneEvaluate(Graph, *Package, State, Poses, I, End, Out, Context, Rows);
			I = End;
		}
	}, Gates, Seconds);
	if (!TestTrue(TEXT("Scene readback completes"), bReady)) return false;
	int32 Evaluations = 0, Agree = 0, RedundantPython = 0, RedundantRdg = 0, NoAreaPython = 0, NoAreaRdg = 0;
	double AreaError = 0, OverlapError = 0;
	for (int32 I = 0; I < N; ++I)
	{
		if (IsAdd[I]) continue;
		++Evaluations;
		const float* E = &Data[I*Width+14];
		FGate Expected;
		Expected.NewArea = E[0]; Expected.Hit = E[1]; Expected.Unique = E[2]; Expected.Inside = int32(E[3]); Expected.Exposed = int32(E[4]); Expected.Samples = int32(E[5]);
		const FGate& Got = Gates[I];
		auto Decision = [](const FGate& G) { return G.Redundant() ? 1 : G.NewArea < 1.f ? 2 : 0; };
		Agree += Decision(Expected) == Decision(Got);
		RedundantPython += Decision(Expected) == 1;
		RedundantRdg += Decision(Got) == 1;
		NoAreaPython += Decision(Expected) == 2;
		NoAreaRdg += Decision(Got) == 2;
		AreaError += FMath::Abs(Expected.NewArea-Got.NewArea);
		OverlapError += FMath::Abs((Expected.Samples ? float(Expected.Inside)/Expected.Samples : 0.f)-(Got.Samples ? float(Got.Inside)/Got.Samples : 0.f));
	}
	AddInfo(FString::Printf(TEXT("Scene gates vs Python: %d / %d decisions agree (redundant %d vs %d, no new area %d vs %d); mean |new area| diff %.3f m2, mean |overlap| diff %.4f; %.1f ms for %d steps"),
		Agree, Evaluations, RedundantPython, RedundantRdg, NoAreaPython, NoAreaRdg, Evaluations ? AreaError/Evaluations : 0.0, Evaluations ? OverlapError/Evaluations : 0.0, 1e3*Seconds, N));
	TestTrue(TEXT("At least 95% of the placement-context decisions agree"), Agree*100 >= Evaluations*95);
	return true;
}

namespace
{
	TArray<float> JsonNumbers(const TArray<TSharedPtr<FJsonValue>>& Values)
	{
		TArray<float> Out;
		for (const TSharedPtr<FJsonValue>& V : Values)
		{
			if (V->Type == EJson::Array) Out.Append(JsonNumbers(V->AsArray()));
			else Out.Add(float(V->AsNumber()));
		}
		return Out;
	}

	bool LoadHeads(FAutomationTestBase& Test, TSharedPtr<FJsonObject>& Heads)
	{
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *FPaths::Combine(FixtureFolder(), TEXT("heads.json"))))
		{
			Test.AddWarning(TEXT("heads.json is missing; run tools/export_ue_model.py"));
			return false;
		}
		return FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Heads) && Heads.IsValid();
	}

	template<typename T>
	bool ReadBack(FRHICommandListImmediate& RHICmdList, FRHIGPUBufferReadback& Readback, TArray<T>& Out, int32 Count)
	{
		if (!Readback.IsReady()) return false;
		Out.SetNumUninitialized(Count);
		FMemory::Memcpy(Out.GetData(), Readback.Lock(Count*sizeof(T)), Count*sizeof(T));
		Readback.Unlock();
		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelPoseHead, "PCGPlugins.MLScatter.Model.PoseHead", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelPoseHead::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	TSharedPtr<FJsonObject> Fixture, Heads;
	TArray<float> Field;
	if (!LoadFixture(*this, Fixture, Field) || !LoadHeads(*this, Heads)) return true;
	const TSharedRef<FTileTerrain> Terrain = MakeShared<FTileTerrain>();
	if (!TestTrue(TEXT("Terrain builds"), Terrain->Build(Field, 384, 256, Error))) return false;
	TArray64<uint8> FeatureBytes;
	if (!TestTrue(TEXT("Feature fixture present"), FFileHelper::LoadFileToArray(FeatureBytes, *FPaths::Combine(FixtureFolder(), TEXT("window_features.f16"))))) return false;
	const TArray<float> Input = LoadFloats(TEXT("window_input.f32"));
	const TArray<float> Lo = JsonNumbers(Heads->GetArrayField(TEXT("lo"))), Vox = JsonNumbers(Heads->GetArrayField(TEXT("vox"))), Cls = JsonNumbers(Heads->GetArrayField(TEXT("cls")));
	TArray<uint32> Picks;
	for (int32 I = 0; I < 64; ++I) Picks.Add(uint32(Cls[I])*uint32(Shape::Voxels)+uint32((int32(Vox[3*I])*128+int32(Vox[3*I+1]))*64+int32(Vox[3*I+2])));
	struct FResult { TArray<FRow> Rows; TArray<FVector4f> Info; bool bReady = false; };
	const TSharedRef<FResult> Result = MakeShared<FResult>();
	const FIntVector LoV = FIntVector(int32(Lo[0]), int32(Lo[1]), int32(Lo[2]));
	ENQUEUE_RENDER_COMMAND(PDPoseHeadTest)([Package, Terrain, Picks, Input, FeatureBytes, LoV, Result](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder Graph(RHICmdList);
		FRDGBufferRef X = FPackage::CreateTensor(Graph, Shape::Input, 4, TEXT("PD.TestX"));
		Graph.QueueBufferUpload(X, Input.GetData(), Input.Num()*4, ERDGInitialDataFlags::None);
		FRDGBufferRef Features = FPackage::CreateTensor(Graph, Shape::Feature, 2, TEXT("PD.TestFeatures"));
		Graph.QueueBufferUpload(Features, FeatureBytes.GetData(), FeatureBytes.Num(), ERDGInitialDataFlags::None);
		FPicks P;
		P.Picks = CreateStructuredBuffer(Graph, TEXT("PD.TestPicks"), Picks);
		TArray<float> Zeros;
		Zeros.Init(0.f, 64);
		P.LogProb = CreateStructuredBuffer(Graph, TEXT("PD.TestLogProb"), Zeros);
		P.Count = CreateStructuredBuffer(Graph, TEXT("PD.TestPickCount"), TArray<uint32>{64u});
		FRDGBufferRef Field = CreateStructuredBuffer(Graph, TEXT("PD.TestField"), Terrain->Field);
		FRDGBufferRef Candidates = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FRow), MaxPicks), TEXT("PD.TestCandidates"));
		FRDGBufferRef Info = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(16, 2*MaxPicks), TEXT("PD.TestInfo"));
		AddClearUAVPass(Graph, Graph.CreateUAV(Candidates), 0u);
		AddClearUAVPass(Graph, Graph.CreateUAV(Info), 0u);
		AddPoseHead(Graph, *Package, *Terrain, Field, X, Features, 2, LoV, P, Candidates, Info);
		FRHIGPUBufferReadback ReadRows(TEXT("PD.ReadRows")), ReadInfo(TEXT("PD.ReadInfo"));
		AddEnqueueCopyPass(Graph, &ReadRows, Candidates, MaxPicks*sizeof(FRow));
		AddEnqueueCopyPass(Graph, &ReadInfo, Info, 2*MaxPicks*16);
		Graph.Execute();
		RHICmdList.SubmitCommandsAndFlushGPU();
		RHICmdList.BlockUntilGPUIdle();
		Result->bReady = ReadBack(RHICmdList, ReadRows, Result->Rows, MaxPicks) && ReadBack(RHICmdList, ReadInfo, Result->Info, 2*MaxPicks);
	});
	FlushRenderingCommands();
	if (!TestTrue(TEXT("Pose head readback completes"), Result->bReady)) return false;
	const TArray<float> Contact = JsonNumbers(Heads->GetArrayField(TEXT("contact"))), Angles = JsonNumbers(Heads->GetArrayField(TEXT("angles")));
	const TArray<float> Rotation = JsonNumbers(Heads->GetArrayField(TEXT("rotation"))), Pos = JsonNumbers(Heads->GetArrayField(TEXT("pos")));
	float ContactError = 0, AngleError = 0, RotationError = 0, PositionError = 0;
	for (int32 I = 0; I < 64; ++I)
	{
		const FRow& R = Result->Rows[I];
		const FVector4f Rows[3] = {R.R0, R.R1, R.R2};
		for (int32 K = 0; K < 3; ++K)
		{
			ContactError = FMath::Max(ContactError, FMath::Abs(Result->Info[2*I][K]-Contact[3*I+K]));
			AngleError = FMath::Max(AngleError, FMath::Abs(Result->Info[2*I+1][K]-FMath::RadiansToDegrees(Angles[3*I+K])));
			PositionError = FMath::Max(PositionError, FMath::Abs(Rows[K].W-Pos[3*I+K]));
			for (int32 C = 0; C < 3; ++C) RotationError = FMath::Max(RotationError, FMath::Abs(Rows[K][C]-Rotation[9*I+3*K+C]));
		}
	}
	for (int32 I = 0; I < 2; ++I)
		AddInfo(FString::Printf(TEXT("Pick %d: contact %s (expected %.3f %.3f %.3f), angles %s (expected %.3f %.3f %.3f deg), row0 %s (expected %.4f %.4f %.4f)"), I,
			*Result->Info[2*I].ToString(), Contact[3*I], Contact[3*I+1], Contact[3*I+2], *Result->Info[2*I+1].ToString(),
			FMath::RadiansToDegrees(Angles[3*I]), FMath::RadiansToDegrees(Angles[3*I+1]), FMath::RadiansToDegrees(Angles[3*I+2]),
			*Result->Rows[I].R0.ToString(), Rotation[9*I], Rotation[9*I+1], Rotation[9*I+2]));
	AddInfo(FString::Printf(TEXT("Pose head vs PyTorch: contact %.2e m, residual angles %.2e deg, rotation %.2e, position %.2e m (64 picks)"),
		ContactError, AngleError, RotationError, PositionError));
	TestTrue(TEXT("Contacts match"), ContactError < 2e-3f);
	TestTrue(TEXT("Residual angles match"), AngleError < .05f);
	TestTrue(TEXT("Rotations match"), RotationError < 1e-3f);
	TestTrue(TEXT("Positions match"), PositionError < 1e-2f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelCritic, "PCGPlugins.MLScatter.Model.Critic", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelCritic::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	TSharedPtr<FJsonObject> Fixture, Heads;
	TArray<float> Field;
	if (!LoadFixture(*this, Fixture, Field) || !LoadHeads(*this, Heads)) return true;
	const TSharedRef<FTileTerrain> Terrain = MakeShared<FTileTerrain>();
	if (!TestTrue(TEXT("Terrain builds"), Terrain->Build(Field, 384, 256, Error))) return false;
	const TArray<float> Input = LoadFloats(TEXT("window_input.f32"));
	const TArray<float> Lo = JsonNumbers(Heads->GetArrayField(TEXT("lo"))), Geo = JsonNumbers(Heads->GetArrayField(TEXT("geo")));
	const TArray<float> Rotation = JsonNumbers(Heads->GetArrayField(TEXT("rotation"))), Pos = JsonNumbers(Heads->GetArrayField(TEXT("pos")));
	TArray<FRow> Rows;
	for (int32 I = 0; I < 64; ++I)
	{
		FRow R;
		R.R0 = FVector4f(Rotation[9*I], Rotation[9*I+1], Rotation[9*I+2], Pos[3*I]);
		R.R1 = FVector4f(Rotation[9*I+3], Rotation[9*I+4], Rotation[9*I+5], Pos[3*I+1]);
		R.R2 = FVector4f(Rotation[9*I+6], Rotation[9*I+7], Rotation[9*I+8], Pos[3*I+2]);
		R.Info = FIntVector4(int32(Geo[I]), 0, 0, I);
		Rows.Add(R);
	}
	struct FResult { TArray<FVector4f> Out, Base; bool bReady = false; };
	const TSharedRef<FResult> Result = MakeShared<FResult>();
	const FIntVector LoV = FIntVector(int32(Lo[0]), int32(Lo[1]), int32(Lo[2]));
	ENQUEUE_RENDER_COMMAND(PDCriticTest)([Package, Terrain, Rows, Input, LoV, Result](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder Graph(RHICmdList);
		FRDGBufferRef X = FPackage::CreateTensor(Graph, Shape::Input, 4, TEXT("PD.TestCanvas"));
		Graph.QueueBufferUpload(X, Input.GetData(), Input.Num()*4, ERDGInitialDataFlags::None);
		FRDGBufferRef Field = CreateStructuredBuffer(Graph, TEXT("PD.TestField"), Terrain->Field);
		FRDGBufferRef Poses = CreateStructuredBuffer(Graph, TEXT("PD.TestCriticPoses"), Rows);
		FRDGBufferRef Out = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(16, Rows.Num()), TEXT("PD.TestCriticOut"));
		FRDGBufferRef Base = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(16, Rows.Num()), TEXT("PD.TestCriticBase"));
		AddCritic(Graph, *Package, *Terrain, Field, X, LoV, Poses, Rows.Num(), nullptr, true, Out);
		AddCritic(Graph, *Package, *Terrain, Field, X, LoV, Poses, Rows.Num(), nullptr, false, Base);
		FRHIGPUBufferReadback ReadOut(TEXT("PD.ReadCritic")), ReadBase(TEXT("PD.ReadCriticBase"));
		AddEnqueueCopyPass(Graph, &ReadOut, Out, Rows.Num()*16);
		AddEnqueueCopyPass(Graph, &ReadBase, Base, Rows.Num()*16);
		Graph.Execute();
		RHICmdList.SubmitCommandsAndFlushGPU();
		RHICmdList.BlockUntilGPUIdle();
		Result->bReady = ReadBack(RHICmdList, ReadOut, Result->Out, Rows.Num()) && ReadBack(RHICmdList, ReadBase, Result->Base, Rows.Num());
	});
	FlushRenderingCommands();
	if (!TestTrue(TEXT("Critic readback completes"), Result->bReady)) return false;
	const TArray<float> Deform = JsonNumbers(Heads->GetArrayField(TEXT("deform_logit"))), Redundant = JsonNumbers(Heads->GetArrayField(TEXT("redundant_logit")));
	const TArray<float> Score = JsonNumbers(Heads->GetArrayField(TEXT("log_score")));
	float DeformError = 0, RedundantError = 0, ScoreError = 0, BaseError = 0;
	for (int32 I = 0; I < 64; ++I)
	{
		DeformError = FMath::Max(DeformError, FMath::Abs(Result->Out[I].X-Deform[I])/(1+FMath::Abs(Deform[I])));
		BaseError = FMath::Max(BaseError, FMath::Abs(Result->Base[I].X-Deform[I])/(1+FMath::Abs(Deform[I])));
		RedundantError = FMath::Max(RedundantError, FMath::Abs(Result->Out[I].Y-Redundant[I])/(1+FMath::Abs(Redundant[I])));
		ScoreError = FMath::Max(ScoreError, FMath::Abs(Result->Out[I].Z-Score[I])/(1+FMath::Abs(Score[I])));
	}
	AddInfo(FString::Printf(TEXT("Critic vs PyTorch (relative): deform %.2e (base only %.2e), redundant %.2e, log score %.2e"), DeformError, BaseError, RedundantError, ScoreError));
	TestTrue(TEXT("Deformation logits match"), DeformError < 1e-3f && BaseError < 1e-3f);
	TestTrue(TEXT("Redundancy logits match"), RedundantError < 1e-2f);
	TestTrue(TEXT("Score logits match"), ScoreError < 1e-2f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelSample, "PCGPlugins.MLScatter.Model.Sample", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelSample::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	TSharedPtr<FJsonObject> Fixture;
	TArray<float> Field;
	if (!LoadFixture(*this, Fixture, Field)) return true;
	const TSharedRef<FTileTerrain> Terrain = MakeShared<FTileTerrain>();
	if (!TestTrue(TEXT("Terrain builds"), Terrain->Build(Field, 384, 256, Error))) return false;
	const TArray<float> Heat = LoadFloats(TEXT("window_heat.f32"));
	if (!TestEqual(TEXT("Heat fixture size"), int64(Heat.Num()), int64(Shape::Heat))) return false;
	const FIntVector Lo = Terrain->Windows[1];
	struct FResult { TArray<uint32> Picks, Count, Edge; TArray<float> LogProb; double Seconds = 0; bool bReady = false; };
	const TSharedRef<FResult> Result = MakeShared<FResult>();
	ENQUEUE_RENDER_COMMAND(PDSampleTest)([Package, Terrain, Heat, Lo, Result](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder Graph(RHICmdList);
		FRDGBufferRef HeatBuffer = FPackage::CreateTensor(Graph, Shape::Heat, 4, TEXT("PD.TestHeat"));
		Graph.QueueBufferUpload(HeatBuffer, Heat.GetData(), Heat.Num()*4, ERDGInitialDataFlags::None);
		const FTerrainBuffers TerrainBuffers = UploadTerrain(Graph, *Terrain);
		FRDGBufferRef Field = CreateStructuredBuffer(Graph, TEXT("PD.TestField"), Terrain->Field);
		FRDGBufferRef Edge = AddEdgeMask(Graph, *Package, *Terrain, Field);
		FSampleSettings Settings;
		Settings.MaxPicks = 64;
		Settings.Seed = 7;
		RHICmdList.SubmitCommandsAndFlushGPU();
		RHICmdList.BlockUntilGPUIdle();
		const FPicks Picks = AddSample(Graph, *Package, *Terrain, HeatBuffer, TerrainBuffers.Columns0, Edge, Lo, Settings);
		FRHIGPUBufferReadback ReadPicks(TEXT("PD.ReadPicks")), ReadCount(TEXT("PD.ReadCount")), ReadLog(TEXT("PD.ReadLog")), ReadEdge(TEXT("PD.ReadEdge"));
		const int32 EdgeCount = 10*Terrain->Shape.X*Terrain->Shape.Y;
		AddEnqueueCopyPass(Graph, &ReadPicks, Picks.Picks, MaxPicks*4);
		AddEnqueueCopyPass(Graph, &ReadCount, Picks.Count, 4);
		AddEnqueueCopyPass(Graph, &ReadLog, Picks.LogProb, MaxPicks*4);
		AddEnqueueCopyPass(Graph, &ReadEdge, Edge, EdgeCount*4);
		const double Start = FPlatformTime::Seconds();
		Graph.Execute();
		RHICmdList.SubmitCommandsAndFlushGPU();
		RHICmdList.BlockUntilGPUIdle();
		Result->Seconds = FPlatformTime::Seconds()-Start;
		Result->bReady = ReadBack(RHICmdList, ReadPicks, Result->Picks, MaxPicks) && ReadBack(RHICmdList, ReadCount, Result->Count, 1)
			&& ReadBack(RHICmdList, ReadLog, Result->LogProb, MaxPicks) && ReadBack(RHICmdList, ReadEdge, Result->Edge, EdgeCount);
	});
	FlushRenderingCommands();
	if (!TestTrue(TEXT("Sample readback completes"), Result->bReady)) return false;
	// CPU legality and log-softmax of the same window.
	const int32 GX = Terrain->Shape.X, GY = Terrain->Shape.Y, Columns = GX*GY;
	const double LiftLo = -29.645139, LiftHi = 3.494595;
	TArray<uint8> Legal;
	Legal.SetNumZeroed(Shape::Heat);
	double Max = -1e30;
	int64 LegalCount = 0;
	for (int64 E = 0; E < int64(Shape::Heat); ++E)
	{
		const int64 V = E%int64(Shape::Voxels), Class = E/int64(Shape::Voxels);
		const int32 X = int32(V/(128*64)), Y = int32((V/64)%128), Z = int32(V%64);
		if (X < 8 || Y < 8 || X >= 120 || Y >= 120) continue;
		const double CX = Terrain->Origin.X+(Lo.X+X+.5)*2, CY = Terrain->Origin.Y+(Lo.Y+Y+.5)*2;
		if (CX < -128 || CX >= 128 || CY < -128 || CY >= 128) continue;
		const int32 Column = (Lo.X+X)*GY+Lo.Y+Y;
		const double Lift = Terrain->Origin.Z+(Lo.Z+Z+.5)*2-Terrain->Columns0[Column].X;
		if (Lift < LiftLo || Lift > LiftHi || Result->Edge[Class*Columns+Column] == 0) continue;
		Legal[E] = 1;
		++LegalCount;
		Max = FMath::Max(Max, double(Heat[E])/.7);
	}
	double Sum = 0;
	for (int64 E = 0; E < int64(Shape::Heat); ++E) if (Legal[E]) Sum += FMath::Exp(double(Heat[E])/.7-Max);
	const double Lse = Max+FMath::Loge(Sum);
	const uint32 K = Result->Count[0];
	TSet<uint32> Seen;
	int32 Illegal = 0;
	float LogError = 0;
	double PickedMass = 0;
	for (uint32 I = 0; I < K; ++I)
	{
		const uint32 E = Result->Picks[I];
		Illegal += E >= Shape::Heat || !Legal[E];
		Seen.Add(E);
		if (E < Shape::Heat)
		{
			LogError = FMath::Max(LogError, float(FMath::Abs(Result->LogProb[I]-(Heat[E]/.7-Lse))));
			PickedMass += FMath::Exp(double(Heat[E])/.7-Lse);
		}
	}
	int32 EdgeBlocked = 0;
	for (uint32 V : Result->Edge) EdgeBlocked += V == 0;
	AddInfo(FString::Printf(TEXT("Sample: %u picks of %lld legal elements, %d illegal, %d unique, max |log prob| error %.2e, picked probability mass %.3f, edge-blocked entries %d of %d; %.2f ms"),
		K, LegalCount, Illegal, Seen.Num(), LogError, PickedMass, EdgeBlocked, Result->Edge.Num(), 1e3*Result->Seconds));
	TestEqual(TEXT("Pick count is min(64, legal)"), int64(K), FMath::Min<int64>(64, LegalCount));
	TestEqual(TEXT("All picks are legal"), Illegal, 0);
	TestEqual(TEXT("Picks are distinct"), Seen.Num(), int32(K));
	TestTrue(TEXT("Log probabilities match the CPU log-softmax"), LogError < 1e-3f);
	return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDIncrementalTerrain, "PCGPlugins.MLScatter.Model.IncrementalTerrain", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDIncrementalTerrain::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	constexpr int32 E=256,N=E+1;
	TArray<float> Heights;
	Heights.SetNumUninitialized(N*N);
	for (int32 Z=0;Z<N;++Z) for (int32 X=0;X<N;++X) Heights[Z*N+X]=float(7.*FMath::Sin(X*.4)+4.*FMath::Cos(Z*.7));
	FTileTerrain Original;
	FTileRules OriginalRules;
	FString Error;
	if (!Original.Build(Heights,E,128,Error)) { AddError(Error); return false; }
	OriginalRules.Build(Original);
	for (const FIntRect Dirty:{FIntRect(81,147,87,153),FIntRect(0,0,2,3),FIntRect(E,E,N,N)})
	{
		auto Edited=Heights;
		for (int32 Y=Dirty.Min.Y;Y<Dirty.Max.Y;++Y) for (int32 X=Dirty.Min.X;X<Dirty.Max.X;++X) Edited[Y*N+X]=-64.f;
		FTileTerrain Full,Partial;
		FTileRules FullRules,PartialRules;
		if (!Full.Build(Edited,E,128,Error) || !Partial.Build(Edited,E,128,Error,&Original,Dirty)) { AddError(Error); return false; }
		FullRules.Build(Full); PartialRules.Build(Partial,&OriginalRules,Dirty);
		TestTrue(TEXT("Partial features and padded windows exactly match the full build"),Partial.Cells==Full.Cells && Partial.Columns0==Full.Columns0 && Partial.Columns1==Full.Columns1 && Partial.Shape==Full.Shape && Partial.Origin==Full.Origin && Partial.Windows==Full.Windows);
		TestTrue(TEXT("Rebased targets and validation points retain cold-build GPU order"), PartialRules.Steep==FullRules.Steep && PartialRules.Targets==FullRules.Targets && PartialRules.Directions==FullRules.Directions && PartialRules.Validation==FullRules.Validation);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelSculptPause, "PCGPlugins.MLScatter.Model.SculptPause", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelSculptPause::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	auto Package=FPackage::Get(&Error);
	FTileRollout Rollout;
	FRolloutSettings Settings;
	Settings.Core=32;
	TArray<float> Field;
	Field.Init(0.f,65*65);
	if (!Rollout.Start(Package,MoveTemp(Field),64,{},Settings,Error)) { AddError(Error); return false; }
	for (bool bCancel:{false,true})
	{
		Rollout.SetSculptPaused(true);
		FEventRef Entered;
		auto Worker=Async(EAsyncExecution::Thread,[&] { Entered->Trigger(); return Rollout.Step(); });
		Entered->Wait();
		TestFalse(TEXT("Worker parks while the brush is held"),Worker.WaitFor(FTimespan::FromMilliseconds(80)));
		if (bCancel) Rollout.RequestCancel();
		else Rollout.SetSculptPaused(false);
		TestEqual(TEXT("Release resumes work and cancellation discards it"),Worker.Get(),!bCancel);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPDModelRollout, "PCGPlugins.MLScatter.Model.Rollout", EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FPDModelRollout::RunTest(const FString& Parameters)
{
	using namespace PlaneDeformModel;
	FString Error;
	const TSharedPtr<FPackage, ESPMode::ThreadSafe> Package = FPackage::Get(&Error);
	if (!TestTrue(FString::Printf(TEXT("Model package loads (%s)"), *Error), Package.IsValid())) return false;
	TSharedPtr<FJsonObject> Fixture;
	TArray<float> Field;
	if (!LoadFixture(*this, Fixture, Field)) return true;
	FRolloutSettings Settings;
	Settings.Seed = 1;
	FTileRollout Rollout;
	const double Start = FPlatformTime::Seconds();
	if (!TestTrue(FString::Printf(TEXT("Rollout starts (%s)"), *Error), Rollout.Start(Package, Field, int32(Fixture->GetNumberField(TEXT("extent"))), {}, Settings, Error))) return false;
	int32 Steps = 0;
	TArray<FRolloutRock> Streamed;
	bool bSawEarlyRock = false;
	while (Steps++ < 4096)
	{
		const bool More = Rollout.Step();
		FRolloutRock Rock;
		while (Rollout.DequeueRock(Rock)) Streamed.Add(Rock);
		if (More && Streamed.Num()) bSawEarlyRock = true;
		if (!More) break;
	}
	const double Seconds = FPlatformTime::Seconds()-Start;
	if (!TestTrue(TEXT("Rollout finishes"), Rollout.IsDone())) return false;
	const TArray<FRolloutRock> Rocks = Rollout.NewRocks();
	TestTrue(TEXT("Accepted rocks arrive before tile completion"), bSawEarlyRock);
	TestEqual(TEXT("Streaming emits the final core result exactly once"), Streamed.Num(), Rocks.Num());
	for (int32 I = 0; I < FMath::Min(Streamed.Num(), Rocks.Num()); ++I)
	{
		TestEqual(TEXT("Streamed asset order matches final result"), Streamed[I].Geo, Rocks[I].Geo);
		TestTrue(TEXT("Streamed poses match the final result"), Streamed[I].Position.Equals(Rocks[I].Position, 0) && Streamed[I].Rotation.Equals(Rocks[I].Rotation, 0));
	}
	const FRolloutStats& S = Rollout.Stats;
	for (const FString& Line : S.RoundLog) AddInfo(Line);
	AddInfo(FString::Printf(TEXT("Rollout: %d rocks in the core (%d on the canvas), %d rounds, stop %s; %d steps, %.1f s (setup %.2f, encoders %.2f, windows %.2f: scene %.2f, repair %.2f)"),
		Rocks.Num(), Rollout.AllRocks().Num(), S.Rounds, *S.StopReason, Steps, Seconds, S.SecondsSetup, S.SecondsEncoders, S.SecondsWindows, S.SecondsScene, S.SecondsRepair));
	AddInfo(FString::Printf(TEXT("Walk: proposed %d, accepted %d, clones %d; rejected angle %d, deformation %d, horizontal %d, redundant %d, no area %d; repair attempted %d, repaired %d, failed %d, alternatives %d, skipped %d, pruned %d; encoders %d run / %d reused, windows %d, scene evaluations %d"),
		S.Proposed, S.Accepted, S.Clones, S.RejectedAngle, S.RejectedDeformation, S.RejectedHorizontal, S.RejectedRedundant, S.RejectedNoArea,
		S.RepairAttempted, S.Repaired, S.RepairFailed, S.RepairAlternatives, S.RepairSkipped, S.RepairPruned, S.EncoderRuns, S.EncoderReused, S.WindowsRequested, S.SceneEvaluations));
	AddInfo(FString::Printf(TEXT("Refine: %d candidates, %d steps, %d moves, %d rocks moved, %d recentered, pruned %d without new area and %d redundant; window steep coverage %.4f -> %.4f; %.1f s"),
		S.RefineCandidates, S.RefineSteps, S.RefineMoves, S.RefineMoved, S.RefineRecentered, S.RefinePrunedNoArea, S.RefinePrunedRedundant, S.RefineCoverageBefore,
		S.RefineCoverageAfter, S.SecondsRefine));
	AddInfo(FString::Printf(TEXT("Refine stages: build %.2f s, gates + cover %.2f s, settle %.2f s, prune %.2f s (%d levels); %d candidates decided on the CPU, %d reused, %d pool retries; final records pass %d, footprint %d, angle %d, deformation %d, horizontal %d, lift %d; %lld pool entries"),
		S.SecondsRefineBuild, S.SecondsRefineGates, S.SecondsRefineSettle, S.SecondsRefinePrune, S.RefineLevels, S.RefineSkipped, S.RefineReused, S.RefinePoolRetries,
		S.RefineStatus[0], S.RefineStatus[1], S.RefineStatus[2], S.RefineStatus[3], S.RefineStatus[4], S.RefineStatus[5], S.RefineCoverEntries));
	// The rocks for the offline audit (tools/audit_ue_native.py): tile frame, quaternion x y z w.
	FString Json = TEXT("{\"extent\": 384, \"core\": 256, \"rocks\": [\n");
	for (int32 I = 0; I < Rocks.Num(); ++I)
	{
		const FRolloutRock& R = Rocks[I];
		Json += FString::Printf(TEXT("  {\"geo\": %d, \"pos\": [%.6f, %.6f, %.6f], \"quat\": [%.8f, %.8f, %.8f, %.8f], \"anchor\": [%.6f, %.6f, %.6f], \"round\": %d, \"repair\": %d, \"gpu\": {\"deformation\": %.4f, \"horizontal\": %.4f, \"new_area\": %.4f}}%s\n"),
			R.Geo, R.Position.X, R.Position.Y, R.Position.Z, R.Rotation.X, R.Rotation.Y, R.Rotation.Z, R.Rotation.W, R.Anchor.X, R.Anchor.Y, R.Anchor.Z, R.Round, R.Repair,
			R.Deformation, R.Horizontal, R.NewArea,
			I+1 < Rocks.Num() ? TEXT(",") : TEXT(""));
	}
	Json += FString::Printf(TEXT("], \"seconds\": %.3f, \"rounds\": %d, \"stop\": \"%s\"}\n"), Seconds, S.Rounds, *S.StopReason);
	FFileHelper::SaveStringToFile(Json, *FPaths::Combine(FixtureFolder(), TEXT("../rollout/tileA_rocks.json")));
	TestTrue(TEXT("The tile places rocks"), Rocks.Num() > 0);
	int32 Outside = 0;
	for (const FRolloutRock& R : Rocks) Outside += FMath::Abs(R.Anchor.X) >= 128 || FMath::Abs(R.Anchor.Y) >= 128;
	TestEqual(TEXT("New rocks anchor inside the core"), Outside, 0);
	return true;
}
#endif
