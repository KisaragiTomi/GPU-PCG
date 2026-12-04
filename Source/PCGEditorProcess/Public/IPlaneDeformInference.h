#pragma once

#include "Modules/ModuleInterface.h"
#include "Containers/UnrealString.h"
#include "Templates/Function.h"

class FRHIBuffer;

// Contract implemented by the editor's on-demand DirectML module.
class IPlaneDeformInference : public IModuleInterface
{
public:
	// Called after the input graph fence. The caller owns the three GPU buffers through completion.
	// Null Heat and Features request only the two scalar encoder heads.
	virtual bool Run(const FString& Directory, FRHIBuffer* Input, const float (&Condition)[2], FRHIBuffer* Heat,
		FRHIBuffer* Features, float& Count, float& More, FString& Error, TFunctionRef<bool()> WaitForWork = [] { return true; }) = 0;
};
