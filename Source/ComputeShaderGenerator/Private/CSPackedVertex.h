#pragma once

// CPU side of the tangent-stream encoding in Shaders/Private/CSPackedVertex.ush (PackSnorm8888 / UnpackSnorm8888): four
// signed 8-bit components, x in the lowest byte, the layout VET_PackedNormal / PF_R8G8B8A8_SNORM reads. A stream written in
// one encoding and decoded in another gets its normals wrong without an error anywhere, so the two change together.
//
// Packing rounds with FMath::RoundToInt (halves up) where HLSL round() takes halves to even: a component that lands exactly
// on .5 after scaling by 127 can come out one step apart from the shader's.

#include "CoreMinimal.h"

/** Each component clamped to [-1, 1], scaled by 127 and rounded. */
inline uint32 CSPackSnorm8888(const FVector4f& V)
{
	const int32 X = FMath::RoundToInt(FMath::Clamp(V.X, -1.0f, 1.0f) * 127.0f);
	const int32 Y = FMath::RoundToInt(FMath::Clamp(V.Y, -1.0f, 1.0f) * 127.0f);
	const int32 Z = FMath::RoundToInt(FMath::Clamp(V.Z, -1.0f, 1.0f) * 127.0f);
	const int32 W = FMath::RoundToInt(FMath::Clamp(V.W, -1.0f, 1.0f) * 127.0f);
	return (uint32(X) & 0xFF) | ((uint32(Y) & 0xFF) << 8) | ((uint32(Z) & 0xFF) << 16) | ((uint32(W) & 0xFF) << 24);
}

/** CSPackSnorm8888's inverse, unclamped like the shader's: each byte read as a signed value over 127. The byte 0x80 would
 *  give -128/127, but packing clamps to [-1, 1] before scaling and never writes it. */
inline FVector4f CSUnpackSnorm8888(uint32 Packed)
{
	auto Component = [](uint32 Byte) { return float(int8(Byte & 0xFFu)) / 127.0f; };
	return FVector4f(Component(Packed), Component(Packed >> 8), Component(Packed >> 16), Component(Packed >> 24));
}
