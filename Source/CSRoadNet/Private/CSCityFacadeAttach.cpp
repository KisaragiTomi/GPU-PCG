// A facade kit's attachments made into the tables the facade's passes read (CSCityFacade.h, FFacadeAttachKit; their layout is
// CSCityFacade.usf's AttachPiecesF / AttachPiecesU / AttachTris / AttachRegions). Each piece is put on the wall by its own wall
// mount, or by its support's with the piece plugged into the support (an air conditioner on its bracket); its parts, its box and
// its numbers are written in that mount's frame (+X into the wall, +Z up). Each slot's module brings the regions of its placement
// profile that face sideways and allow a category of the pieces.
#include "CSCityFacade.h"

#include "CSCityAttachmentProfile.h"
#include "CSCityPlacementProfile.h"
#include "Engine/StaticMesh.h"

namespace CSCity
{
namespace
{
// A category's name as matched: case, spaces, underscores and hyphens aside.
FString CSCityAttach_Key(FName Name)
{
	FString Out = Name.ToString().ToLower();
	for (const TCHAR* Gap : { TEXT(" "), TEXT("_"), TEXT("-") }) Out.ReplaceInline(Gap, TEXT(""));
	return Out;
}

// A profile's anchor that goes on a wall: a SurfaceMount whose +X (into the wall) is level and whose +Z is up.
const FCSCityAttachmentAnchor* CSCityAttach_WallMount(const UCSCityAttachmentProfile& Profile)
{
	for (const FCSCityAttachmentAnchor& Anchor : Profile.Anchors)
	{
		if (Anchor.Role != ECSCityAttachmentAnchorRole::SurfaceMount) continue;
		if (FMath::Abs(Anchor.LocalFrame.GetUnitAxis(EAxis::X).Z) < 0.05 && Anchor.LocalFrame.GetUnitAxis(EAxis::Z).Z > 0.95) return &Anchor;
	}
	return nullptr;
}

// Samples across a footprint this wide: one every 40 cm or so, ends included, no more than the passes take (FACADE_MAX_SAMPLES).
uint32 CSCityAttach_Samples(double Size)
{
	return uint32(FMath::Clamp(FMath::CeilToInt32(Size / 40.0) + 1, 2, int32(FACADE_MAX_SAMPLES)));
}

// A piece's parts' meshes are its PiecesU row's .z and .w, and its rows in PiecesF are its footprint, depth and heights, then each part's
// frame (3 rows) and bounds, as the passes read them (CSCityFacadeShared.ush).
static_assert(FACADE_MAX_PARTS == 2u, "a piece's parts' meshes are PiecesU's .z and .w");
static_assert(ATTACH_PIECE_F == 3u + 4u * FACADE_MAX_PARTS, "a piece's rows in PiecesF");
}

FFacadeAttachKit AttachKit(const UCSCityFacadeKit& Kit, const FFacadeKitShape& Shape, TArray<FString>* Problems, bool bLoad)
{
	FFacadeAttachKit Out;
	auto Problem = [Problems](const FString& Text) { if (Problems) Problems->Add(Text); };
	TArray<FString> Categories;
	for (int32 Entry = 0; Entry < Kit.Attachments.Num(); Entry++)
	{
		const FCSCityFacadeAttachment& Attachment = Kit.Attachments[Entry];
		const UCSCityAttachmentProfile* Piece = Attachment.Piece;
		if (!Piece || Attachment.Weight <= 0.0f) continue;
		const FString Name = Piece->GetName();
		FString Error;
		if (Piece->State != ECSCityAttachmentState::Ready || !Piece->ValidateData(Error))
		{
			Problem(FString::Printf(TEXT("%s: not a valid Ready profile %s"), *Name, *Error));
			continue;
		}
		if (Piece->Placement.Category.IsNone())
		{
			Problem(Name + TEXT(": no placement category"));
			continue;
		}
		if (Out.PiecesU.Num() >= int32(FACADE_MAX_PIECES))
		{
			Problem(FString::Printf(TEXT("%s: more than %d pieces"), *Name, int32(FACADE_MAX_PIECES)));
			continue;
		}
		// What goes on the wall: the piece itself, or its support with the piece plugged into one of its sockets.
		const UCSCityAttachmentProfile* Mounted = Piece;
		FTransform PieceInMounted = FTransform::Identity;
		if (!CSCityAttach_WallMount(*Piece) && Piece->Placement.Support)
		{
			Mounted = Piece->Placement.Support;
			bool bPlugged = false;
			for (const FCSCityAttachmentAnchor& Socket : Mounted->Anchors)
			{
				for (const FCSCityAttachmentAnchor& Plug : Piece->Anchors) if (!bPlugged) bPlugged = UCSCityAttachmentLibrary::ComputeConnectedTransform(Mounted, Socket.AnchorId, FTransform::Identity, Piece, Plug.AnchorId, PieceInMounted, Error);
			}
			if (!bPlugged)
			{
				Problem(FString::Printf(TEXT("%s: no plug of it fits a socket of %s"), *Name, *Mounted->GetName()));
				continue;
			}
		}
		const FCSCityAttachmentAnchor* Mount = CSCityAttach_WallMount(*Mounted);
		// Without bLoad only what is in already (the kit tables load them first, without waiting: CSCityFacadeKit.cpp).
		UStaticMesh* MountedMesh = bLoad ? Mounted->SourceMesh.LoadSynchronous() : Mounted->SourceMesh.Get();
		UStaticMesh* PieceMesh = bLoad ? Piece->SourceMesh.LoadSynchronous() : Piece->SourceMesh.Get();
		if (!Mount || !MountedMesh || !PieceMesh)
		{
			Problem(Name + (Mount ? TEXT(": its mesh does not load") : TEXT(": no wall mount, its own or its support's")));
			continue;
		}
		TArray<TPair<UStaticMesh*, FTransform>, TInlineAllocator<FACADE_MAX_PARTS>> Parts;
		Parts.Emplace(MountedMesh, FTransform::Identity);
		if (Mounted != Piece) Parts.Emplace(PieceMesh, PieceInMounted);
		// Each part's frame in the mount's (part, mounted piece, mount), its mesh's slot, and the box of them all there.
		const FTransform ToMount = Mount->LocalFrame.Inverse();
		FBox Box(ForceInit);
		int32 Slots[FACADE_MAX_PARTS] = {};
		bool bRoom = true;
		for (int32 Part = 0; Part < Parts.Num(); Part++)
		{
			int32 Slot = Out.Meshes.IndexOfByKey(Parts[Part].Key);
			if (Slot == INDEX_NONE && Out.Meshes.Num() < FacadeAttachSlots) Slot = Out.Meshes.Add(Parts[Part].Key);
			bRoom &= Slot != INDEX_NONE;
			Slots[Part] = FMath::Max(Slot, 0);
			Parts[Part].Value = Parts[Part].Value * ToMount;
			const FBox Bounds = Parts[Part].Key->GetBoundingBox();
			for (int32 Corner = 0; Corner < 8; Corner++) Box += Parts[Part].Value.TransformPosition(FVector((Corner & 1) ? Bounds.Max.X : Bounds.Min.X, (Corner & 2) ? Bounds.Max.Y : Bounds.Min.Y, (Corner & 4) ? Bounds.Max.Z : Bounds.Min.Z));
		}
		if (!bRoom)
		{
			Problem(FString::Printf(TEXT("%s: more than %d meshes"), *Name, FacadeAttachSlots));
			continue;
		}
		const FString Key = CSCityAttach_Key(Piece->Placement.Category);
		int32 Bit = Categories.IndexOfByKey(Key);
		if (Bit == INDEX_NONE && Categories.Num() < 32) Bit = Categories.Add(Key);
		if (Bit == INDEX_NONE)
		{
			Problem(Name + TEXT(": more than 32 categories"));
			continue;
		}
		const FCSCityAttachmentPlacement& Placement = Piece->Placement;
		const float Clearance = FMath::Max(Placement.Clearance, 0.0f);
		Out.PiecesF.Add(FVector4f(float(Box.Min.Y), float(Box.Max.Y), float(Box.Min.Z), float(Box.Max.Z)));
		Out.PiecesF.Add(FVector4f(float(Box.Min.X), float(Box.Max.X), Clearance, Attachment.Weight));
		Out.PiecesF.Add(FVector4f(Placement.PreferredHeight, FMath::Max(Placement.HeightSpread, 0.0f), FMath::Max(Placement.MinHeight, 0.0f), FMath::Max(Placement.MaxHeight, 0.0f)));
		for (int32 Part = 0; Part < int32(FACADE_MAX_PARTS); Part++)
		{
			if (Part >= Parts.Num())
			{
				for (int32 Row = 0; Row < 4; Row++) Out.PiecesF.Add(FVector4f::Zero());
				continue;
			}
			// Rows of the part's frame in the mount's: where its X, Y and Z go, then its origin.
			const FTransform& Frame = Parts[Part].Value;
			const FVector Axes[3] = { Frame.TransformVector(FVector::XAxisVector), Frame.TransformVector(FVector::YAxisVector), Frame.TransformVector(FVector::ZAxisVector) };
			const FVector Origin = Frame.GetTranslation();
			for (int32 Row = 0; Row < 3; Row++) Out.PiecesF.Add(FVector4f(float(Axes[0][Row]), float(Axes[1][Row]), float(Axes[2][Row]), float(Origin[Row])));
			const FBox Bounds = Parts[Part].Key->GetBoundingBox();
			Out.PiecesF.Add(FVector4f(FVector3f(Bounds.GetCenter()), float(Bounds.GetExtent().Size())));
		}
		const uint32 Grid = uint32(Parts.Num()) | (CSCityAttach_Samples(Box.Max.Y - Box.Min.Y) << 8) | (CSCityAttach_Samples(Box.Max.Z - Box.Min.Z) << 16);
		Out.PiecesU.Add(FUintVector4(1u << Bit, Grid, uint32(Slots[0]), uint32(Slots[1])));
		Out.Entries.Add(Entry);
		Out.Reach = FMath::Max(Out.Reach, float(FVector::Max(Box.Min.GetAbs(), Box.Max.GetAbs()).Size()) + Clearance);
	}
	if (Out.PiecesU.Num() == 0) return FFacadeAttachKit();

	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		Out.SlotRegions[Slot] = FUintVector4(uint32(Out.Regions.Num()), 0u, 0u, 0u);
		UStaticMesh* Mesh = Shape.bHas[Slot] ? Kit.Module(Slot).Mesh.Get() : nullptr;
		const UCSCityPlacementProfile* Profile = UCSCityPlacementLibrary::GetDefaultProfile(Mesh);
		if (!Profile || Profile->State != ECSCityPlacementState::Ready) continue;
		FString Error;
		if (!Profile->ValidateData(Error))
		{
			Problem(FString::Printf(TEXT("%s: %s"), *Profile->GetName(), *Error));
			continue;
		}
		for (const FCSCityPlacementRegion& Region : Profile->Regions)
		{
			// A wall's (facing sideways), allowing a category of the pieces.
			if (FMath::Abs(Region.OutwardNormal.Z) > 0.1) continue;
			uint32 Bits = 0;
			for (const FName& Category : Region.AllowedCategories)
			{
				const int32 Bit = Categories.IndexOfByKey(CSCityAttach_Key(Category));
				if (Bit != INDEX_NONE) Bits |= 1u << Bit;
			}
			if (Bits == 0) continue;
			TArray<double, TInlineAllocator<64>> Upto;
			double Area = 0.0;
			for (const FIntVector& T : Region.Triangles) Upto.Add(Area += 0.5 * FVector::CrossProduct(Region.Positions[T.Y] - Region.Positions[T.X], Region.Positions[T.Z] - Region.Positions[T.X]).Size());
			if (Area <= 0.0) continue;
			const uint32 First = uint32(Out.Tris.Num() / 3);
			for (int32 K = 0; K < Region.Triangles.Num(); K++)
			{
				const FIntVector& T = Region.Triangles[K];
				Out.Tris.Add(FVector4f(FVector3f(Region.Positions[T.X]), K + 1 == Region.Triangles.Num() ? 1.0f : float(Upto[K] / Area)));
				Out.Tris.Add(FVector4f(FVector3f(Region.Positions[T.Y]), 0.0f));
				Out.Tris.Add(FVector4f(FVector3f(Region.Positions[T.Z]), 0.0f));
			}
			Out.Regions.Add(FUintVector4(First, uint32(Region.Triangles.Num()), Bits, Region.bCurved ? 1u : 0u));
			Out.SlotRegions[Slot].Y++;
		}
	}
	Out.Density = FMath::Max(Kit.AttachmentDensity, 0.0f) / 10000.0f;
	if (Out.Regions.Num() == 0) Problem(TEXT("no module of the kit has a Ready placement profile with a wall region that allows the pieces"));
	return Out;
}
}

TArray<FString> UCSCityFacadeKit::CheckAttachments() const
{
	TArray<FString> Problems;
	// The modules' shape without the attachments, which are worked out once, here, with the reasons.
	if (Attachments.Num() > 0) CSCity::AttachKit(*this, CSCity::KitShape(*this, /*bAttachments*/ false), &Problems);
	return Problems;
}
