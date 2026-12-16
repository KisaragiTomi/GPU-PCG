// The checks both kinds of city profile data asset open their ValidateData with (UCSCityPlacementProfile, UCSCityAttachmentProfile).
// The two carry the same identity and source fields, so the rules for those are written once, here: a valid id, schema version 1, a
// revision from 1, the source mesh, and the SHA-256 of that mesh's geometry as 64 hex digits.
#pragma once

#include "CoreMinimal.h"

namespace CSCity
{
// Whether Profile's identity and source fields keep those rules; Error gets the first one broken, Kind naming the profile in the
// first message ("profile", "attachment profile").
template <typename TProfile>
bool ValidateProfileIdentity(const TProfile& Profile, const TCHAR* Kind, FString& Error)
{
	auto Fail = [&Error](const FString& Message) { Error = Message; return false; };
	if (!Profile.ProfileId.IsValid() || Profile.SchemaVersion != 1 || Profile.DataRevision < 1) return Fail(FString::Printf(TEXT("Invalid %s identity or version."), Kind));
	if (Profile.SourceMesh.IsNull() || Profile.SourceGeometryHash.Len() != 64) return Fail(TEXT("Source mesh and SHA-256 source fingerprint are required."));
	for (TCHAR Ch : Profile.SourceGeometryHash) if (!FChar::IsHexDigit(Ch)) return Fail(TEXT("Source fingerprint must be hexadecimal."));
	return true;
}
}
