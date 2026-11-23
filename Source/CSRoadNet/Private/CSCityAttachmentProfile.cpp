#include "CSCityAttachmentProfile.h"

namespace
{
bool IsRigidFrame(const FTransform& Frame)
{
	return !Frame.ContainsNaN() && Frame.GetRotation().IsNormalized() && Frame.GetScale3D().Equals(FVector::OneVector, 1.e-6);
}

const FCSCityAttachmentAnchor* FindAnchor(const UCSCityAttachmentProfile& Profile, const FGuid& Id)
{
	return Profile.Anchors.FindByPredicate([&Id](const FCSCityAttachmentAnchor& Anchor) { return Anchor.AnchorId == Id; });
}
}

bool UCSCityAttachmentProfile::ValidateData(FString& Error) const
{
	Error.Reset();
	auto Fail = [&Error](const TCHAR* Message) { Error = Message; return false; };
	if (!ProfileId.IsValid() || SchemaVersion != 1 || DataRevision < 1) return Fail(TEXT("Invalid attachment profile identity or version."));
	if (SourceMesh.IsNull() || SourceGeometryHash.Len() != 64) return Fail(TEXT("Source mesh and SHA-256 source fingerprint are required."));
	for (TCHAR Ch : SourceGeometryHash) if (!FChar::IsHexDigit(Ch)) return Fail(TEXT("Source fingerprint must be hexadecimal."));
	if (State != ECSCityAttachmentState::PendingReview && State != ECSCityAttachmentState::Ready && State != ECSCityAttachmentState::Disabled) return Fail(TEXT("Unknown attachment profile state."));
	if (State == ECSCityAttachmentState::Ready && Anchors.IsEmpty()) return Fail(TEXT("A ready profile needs at least one anchor."));
	TSet<FGuid> Ids;
	TSet<FName> Labels;
	for (const FCSCityAttachmentAnchor& Anchor : Anchors)
	{
		if (!Anchor.AnchorId.IsValid() || Ids.Contains(Anchor.AnchorId)) return Fail(TEXT("Anchor identities must be valid and unique within the profile."));
		if (Anchor.Label.IsNone() || Labels.Contains(Anchor.Label)) return Fail(TEXT("Anchor labels must be nonempty and unique within the profile."));
		if (Anchor.InterfaceType.IsNone() || Anchor.MaxConnections < 1) return Fail(TEXT("An anchor needs an interface and a positive connection capacity."));
		if (!IsRigidFrame(Anchor.LocalFrame)) return Fail(TEXT("Anchor frames must be finite, with normalized rotation and unit scale."));
		if (Anchor.ContactVertices.IsEmpty() != Anchor.ContactTriangles.IsEmpty()) return Fail(TEXT("Contact vertices and triangles must both be present or both empty."));
		for (const FVector2D& P : Anchor.ContactVertices) if (P.ContainsNaN()) return Fail(TEXT("Contact vertices must be finite."));
		for (const FIntVector& T : Anchor.ContactTriangles)
		{
			if (!Anchor.ContactVertices.IsValidIndex(T.X) || !Anchor.ContactVertices.IsValidIndex(T.Y) || !Anchor.ContactVertices.IsValidIndex(T.Z)) return Fail(TEXT("Contact triangle index out of range."));
			const FVector2D A = Anchor.ContactVertices[T.Y] - Anchor.ContactVertices[T.X];
			const FVector2D B = Anchor.ContactVertices[T.Z] - Anchor.ContactVertices[T.X];
			if (A.X * B.Y - A.Y * B.X <= 1.e-8) return Fail(TEXT("Contact triangle must be nondegenerate and face anchor +X."));
		}
		switch (Anchor.Role)
		{
		case ECSCityAttachmentAnchorRole::SurfaceMount:
		case ECSCityAttachmentAnchorRole::Plug:
		case ECSCityAttachmentAnchorRole::Socket:
		case ECSCityAttachmentAnchorRole::Peer: break;
		default: return Fail(TEXT("Unknown anchor role."));
		}
		Ids.Add(Anchor.AnchorId);
		Labels.Add(Anchor.Label);
	}
	const FCSCityAttachmentPlacement& P = Placement;
	if (!FMath::IsFinite(P.PreferredHeight) || !FMath::IsFinite(P.HeightSpread) || !FMath::IsFinite(P.MinHeight) || !FMath::IsFinite(P.MaxHeight) || !FMath::IsFinite(P.Clearance)) return Fail(TEXT("Placement numbers must be finite."));
	if (P.HeightSpread < 0.0f || P.MinHeight < 0.0f || P.MaxHeight < 0.0f || P.Clearance < 0.0f) return Fail(TEXT("Placement spread, heights and clearance cannot be negative."));
	if (P.MaxHeight > 0.0f && P.MaxHeight < P.MinHeight) return Fail(TEXT("Placement MaxHeight is below MinHeight."));
	if (P.Support == this) return Fail(TEXT("A piece cannot be its own support."));
	return true;
}

bool UCSCityAttachmentLibrary::AreAnchorsCompatible(const UCSCityAttachmentProfile* HostProfile, FGuid HostAnchorId,
	const UCSCityAttachmentProfile* GuestProfile, FGuid GuestAnchorId, FString& Error)
{
	Error.Reset();
	auto Fail = [&Error](const TCHAR* Message) { Error = Message; return false; };
	if (!HostProfile || !GuestProfile) return Fail(TEXT("Both attachment profiles are required."));
	if (!HostProfile->ValidateData(Error) || !GuestProfile->ValidateData(Error)) return false;
	if (HostProfile->State != ECSCityAttachmentState::Ready || GuestProfile->State != ECSCityAttachmentState::Ready) return Fail(TEXT("Only reviewed Ready profiles may be connected."));
	const auto* Host = FindAnchor(*HostProfile, HostAnchorId);
	const auto* Guest = FindAnchor(*GuestProfile, GuestAnchorId);
	if (!Host || !Guest) return Fail(TEXT("Anchor ID not found in its profile."));
	if (Host->InterfaceType != Guest->InterfaceType) return Fail(TEXT("Anchor interface types differ."));
	using Role = ECSCityAttachmentAnchorRole;
	const bool bMatches = (Host->Role == Role::Socket && Guest->Role == Role::Plug)
		|| (Host->Role == Role::Plug && Guest->Role == Role::Socket)
		|| (Host->Role == Role::Peer && Guest->Role == Role::Peer);
	if (!bMatches) return Fail(TEXT("Roles must be Plug/Socket or Peer/Peer. SurfaceMount requires a verified building region."));
	return true;
}

bool UCSCityAttachmentLibrary::ComputeConnectedTransform(const UCSCityAttachmentProfile* HostProfile, FGuid HostAnchorId,
	const FTransform& HostWorld, const UCSCityAttachmentProfile* GuestProfile, FGuid GuestAnchorId,
	FTransform& GuestWorld, FString& Error)
{
	GuestWorld = FTransform::Identity;
	if (!AreAnchorsCompatible(HostProfile, HostAnchorId, GuestProfile, GuestAnchorId, Error)) return false;
	if (!IsRigidFrame(HostWorld))
	{
		Error = TEXT("Host world transform must be finite, with normalized rotation and unit scale; scaled devices need separate authored profiles.");
		return false;
	}
	const auto* Host = FindAnchor(*HostProfile, HostAnchorId);
	const auto* Guest = FindAnchor(*GuestProfile, GuestAnchorId);
	// Exact 180 degrees about local Z, avoiding float-pi drift on repeated/reversed connections.
	const FTransform OpposedFrame(FQuat(0, 0, 1, 0));
	// UE composes A * B by applying A first. The guest anchor must land at the opposed host anchor.
	const FTransform Candidate = Guest->LocalFrame.Inverse() * OpposedFrame * Host->LocalFrame * HostWorld;
	if (!IsRigidFrame(Candidate))
	{
		Error = TEXT("Connected transform is not a finite rigid frame.");
		return false;
	}
	GuestWorld = Candidate;
	return true;
}
