// CSCity.ProbePSOs: creates the compute pipelines of the global shaders whose type names contain a text (default CSCity), one at a time on the
// render thread, and logs how long each took; nothing is dispatched, so only the driver's compiler runs (11-24: the first run of the wave 8
// shaders on the NVIDIA card stalled the machine while their pipelines were new to its driver). Before each one, "start <type> #<permutation>"
// is appended to Saved/CSCityPsoProbe.txt, so a compile that never returns is named there even when the process is killed.

#include "CoreMinimal.h"
#include "CSRoadNet.h"
#include "GlobalShader.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RenderingThread.h"
#include "RHI.h"
#include "Shader.h"

namespace
{
FAutoConsoleCommand GCSCityProbePSOs(
	TEXT("CSCity.ProbePSOs"),
	TEXT("Creates the compute pipelines of the global shaders whose type names contain the argument (default CSCity), one at a time, logging each one's time. Nothing is dispatched."),
	FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
	{
		const FString Filter = Args.Num() > 0 ? Args[0] : FString(TEXT("CSCity"));
		const FString Progress = FPaths::ProjectSavedDir() / TEXT("CSCityPsoProbe.txt");
		FFileHelper::SaveStringToFile(FString::Printf(TEXT("probe %s on %s\n"), *Filter, *GRHIAdapterName), *Progress);
		ENQUEUE_RENDER_COMMAND(CSCityProbePSOs)([Filter, Progress](FRHICommandListImmediate&)
		{
			FGlobalShaderMap* Map = GetGlobalShaderMap(GMaxRHIFeatureLevel);
			TArray<TPair<double, FString>> Times;
			for (TLinkedList<FShaderType*>::TIterator It(FShaderType::GetTypeList()); It; It.Next())
			{
				FShaderType* Type = *It;
				if (!Type || Type->GetFrequency() != SF_Compute || !Type->GetGlobalShaderType()) continue;
				const FString Name = Type->GetName();
				if (!Name.Contains(Filter)) continue;
				for (int32 Permutation = 0; Permutation < Type->GetPermutationCount(); Permutation++)
				{
					const TShaderRef<FShader> Shader = Map->GetShader(Type, Permutation);
					if (!Shader.IsValid()) continue;
					FRHIComputeShader* Compute = Shader.GetComputeShader();
					if (!Compute) continue;
					const FString Label = FString::Printf(TEXT("%s #%d"), *Name, Permutation);
					FFileHelper::SaveStringToFile(TEXT("start ") + Label + TEXT("\n"), *Progress, FFileHelper::EEncodingOptions::AutoDetect, &IFileManager::Get(), FILEWRITE_Append);
					const double Start = FPlatformTime::Seconds();
					const FComputePipelineStateInitializer Initializer = { Compute, 0 };
					const FComputePipelineStateRHIRef Pipeline = RHICreateComputePipelineState(Initializer);
					const double Ms = (FPlatformTime::Seconds() - Start) * 1000.0;
					FFileHelper::SaveStringToFile(FString::Printf(TEXT("done %s %.1f ms%s\n"), *Label, Ms, Pipeline.IsValid() ? TEXT("") : TEXT(" (none)")), *Progress,
						FFileHelper::EEncodingOptions::AutoDetect, &IFileManager::Get(), FILEWRITE_Append);
					Times.Emplace(Ms, Label);
				}
			}
			Times.Sort([](const TPair<double, FString>& A, const TPair<double, FString>& B) { return A.Key > B.Key; });
			double Total = 0.0;
			for (const TPair<double, FString>& Time : Times) Total += Time.Key;
			UE_LOG(LogCSRoadNet, Display, TEXT("CSCITYPSO %d pipelines, %.1f ms in all; the slowest:"), Times.Num(), Total);
			for (int32 I = 0; I < FMath::Min(Times.Num(), 15); I++) UE_LOG(LogCSRoadNet, Display, TEXT("CSCITYPSO %9.1f ms  %s"), Times[I].Key, *Times[I].Value);
			FFileHelper::SaveStringToFile(FString::Printf(TEXT("finished %d pipelines, %.1f ms\n"), Times.Num(), Total), *Progress, FFileHelper::EEncodingOptions::AutoDetect,
				&IFileManager::Get(), FILEWRITE_Append);
		});
	}));
}
