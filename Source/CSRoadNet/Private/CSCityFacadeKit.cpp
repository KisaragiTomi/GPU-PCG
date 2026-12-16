// A facade kit's own: the meshes its attachments need, loaded without waiting, and the tables the writes take from it, worked out once and
// kept until the kit or what they were read from changes (CSCityFacade.h, "A kit's tables"; CityEditGpu A5).
#include "CSCityFacadeKit.h"

#include "AssetCompilingManager.h"
#include "Containers/Ticker.h"
#include "CSCityAttachmentProfile.h"
#include "CSCityFacade.h"
#include "CSCityFieldActor.h"
#include "CSCityPlacementProfile.h"
#include "Engine/StaticMesh.h"
#include "Hash/xxhash.h"
#include "UObject/GCObject.h"
#include "UObject/ObjectKey.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace CSCity
{
namespace
{
// The kit's own fields that KitShape and AttachKit read, hashed: tables worked out from other values are worked out again, whether or not
// anyone said the kit changed. A field KitShape comes to read goes in here too.
uint64 CSCityKitTables_Fingerprint(const UCSCityFacadeKit& Kit)
{
	FXxHash64Builder Hash;
	auto Add = [&Hash](const auto& Value) { Hash.Update(&Value, sizeof(Value)); };
	for (int32 Slot = 0; Slot < FacadeSlots; Slot++)
	{
		const FCSCityFacadeModule& Module = Kit.Module(Slot);
		const UStaticMesh* Mesh = Module.Mesh.Get();
		Add(Mesh);
		Add(Module.QuarterTurns);
	}
	for (const float Value : { Kit.BayWidth, Kit.StoreyHeight, Kit.GroundStoreyHeight, Kit.WindowChance, Kit.SideWindowChance, Kit.BackWindowChance, Kit.GroundWindowChance, Kit.BoxWeight,
		Kit.LWeight, Kit.UWeight, Kit.TWeight, Kit.CourtyardWeight, Kit.SetbackChance, Kit.PodiumChance, Kit.OverhangChance, Kit.ColumnInset, Kit.PlinthSink, Kit.PlatformDepth,
		Kit.PlatformMinDrop, Kit.AttachmentDensity }) Add(Value);
	for (const int32 Value : { Kit.ColumnGroup, Kit.MinSetbackStoreys, Kit.OverhangBays, Kit.ColumnEvery, Kit.StairEvery }) Add(Value);
	const FCSCityFacadePipes& Pipes = Kit.Pipes;
	for (const float Value : { Pipes.Chance, Pipes.BranchChance, Pipes.FullHeightChance, Pipes.FromBaseChance, Pipes.Diameter, Pipes.ThinDiameter, Pipes.BranchHeight, Pipes.BracketEvery }) Add(Value);
	for (const int32 Value : { Pipes.Companions, Pipes.BranchBays }) Add(Value);
	Add(Kit.bPlacedByOrigin);
	const int32 Pieces = Kit.Attachments.Num();
	Add(Pieces);
	for (const FCSCityFacadeAttachment& Attachment : Kit.Attachments)
	{
		const UCSCityAttachmentProfile* Piece = Attachment.Piece.Get();
		Add(Piece);
		Add(Attachment.Weight);
	}
	return Hash.Finalize().Hash;
}

// Automation tests and commandlets wait for a load there and then: nothing they do is interactive.
bool CSCityKitTables_MayWait()
{
	return GIsAutomationTesting || IsRunningCommandlet();
}

// The tables of the kits asked for, by kit, and what moves them. Game thread only.
class FCSCityKitTablesCache : public FGCObject
{
public:
	struct FEntry
	{
		uint64 Fingerprint = 0;
		uint32 Revision = 0;
		TSharedPtr<const FFacadeKitTables> Tables;
		// What the tables point to (the meshes), kept while they are.
		TArray<TObjectPtr<UObject>> Held;
		// The packages of its attachments' meshes it waits for, and who is to hear once they are all in.
		TSet<FName> Loading;
		TMap<FObjectKey, TFunction<void()>> Waiting;
	};
	TMap<FObjectKey, FEntry> Entries;
	// Moved by any change of what tables are read from: an entry worked out at another revision is worked out again.
	uint32 Revision = 1;
	// The meshes the entries read: a change of another mesh moves nothing.
	TSet<FObjectKey> Meshes;
	// The attachments' packages on their way (the meshes wanted from each), and those that came back without one of them: not asked for
	// again until something the tables are read from changes or an asset of theirs comes in after all (a piece whose mesh is not to be had
	// is left out, as LoadSynchronous failing left it out).
	struct FRequest
	{
		int32 Id = INDEX_NONE;
		TArray<FSoftObjectPath> Paths;
	};
	TMap<FName, FRequest> Requests;
	TSet<FName> Tried;
	// The meshes that came in, kept until the garbage collection after it: those waiting on them work their tables out first.
	TArray<TObjectPtr<UObject>> Arrived;
	// Those to tell, a tick after their meshes are in.
	TArray<TFunction<void()>> Ready;
	bool bReadyScheduled = false;

	static FCSCityKitTablesCache& Get()
	{
		// Never destroyed: the delegates it listens to outlive any order of static destruction.
		static FCSCityKitTablesCache* Cache = nullptr;
		if (!Cache)
		{
			Cache = new FCSCityKitTablesCache();
			Cache->Listen();
		}
		return *Cache;
	}

	virtual void AddReferencedObjects(FReferenceCollector& Collector) override
	{
		for (TPair<FObjectKey, FEntry>& Pair : Entries) Collector.AddReferencedObjects(Pair.Value.Held);
		Collector.AddReferencedObjects(Arrived);
	}

	virtual FString GetReferencerName() const override
	{
		return TEXT("CSCity kit tables");
	}

	// What tables are read from changed: every entry is worked out again when next asked, and what did not load is tried again.
	void Bump()
	{
		Revision++;
		Tried.Reset();
	}

	// An object changed (an edit, Modify, undo or redo, a mesh rebuilt): the tables move if they may have read it.
	void Touched(const UObject* Object)
	{
		if (!Object || Entries.Num() == 0) return;
		const bool bMesh = Object->IsA<UStaticMesh>() && (Meshes.Contains(FObjectKey(Object)) || (Tried.Num() > 0 && Tried.Contains(Object->GetPackage()->GetFName())));
		if (bMesh || Object->IsA<UCSCityFacadeKit>() || Object->IsA<UCSCityAttachmentProfile>() || Object->IsA<UCSCityPlacementProfile>() || Object->IsA<UCSCityPlacementBinding>()) Bump();
	}

	void Listen()
	{
#if WITH_EDITOR
		FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([](UObject* Object, FPropertyChangedEvent&) { Get().Touched(Object); });
		FCoreUObjectDelegates::OnObjectModified.AddLambda([](UObject* Object) { Get().Touched(Object); });
		FCoreUObjectDelegates::OnObjectTransacted.AddLambda([](UObject* Object, const FTransactionObjectEvent&) { Get().Touched(Object); });
		FCoreUObjectDelegates::OnObjectsReplaced.AddLambda([](const FCoreUObjectDelegates::FReplacementObjectMap&) { Get().Bump(); });
		FAssetCompilingManager::Get().OnAssetPostCompileEvent().AddLambda([](const TArray<FAssetCompileData>& Compiled)
		{
			for (const FAssetCompileData& One : Compiled) Get().Touched(One.Asset.Get());
		});
		// A mesh that had not been to be had came in after all.
		FCoreUObjectDelegates::OnAssetLoaded.AddLambda([](UObject* Object)
		{
			FCSCityKitTablesCache& Cache = Get();
			if (Object && Cache.Tried.Num() > 0 && Cache.Tried.Contains(Object->GetPackage()->GetFName())) Cache.Bump();
		});
#endif
		FCoreUObjectDelegates::OnPackageReloaded.AddLambda([](EPackageReloadPhase, FPackageReloadedEvent*) { Get().Bump(); });
		// The entries of kits gone go with what they held.
		FCoreUObjectDelegates::GetPostGarbageCollect().AddLambda([]() { Get().Prune(); });
	}

	void Prune()
	{
		Arrived.Reset();
		for (auto It = Entries.CreateIterator(); It; ++It) if (!It.Key().ResolveObjectPtr()) It.RemoveCurrent();
		Meshes.Reset();
		for (const TPair<FObjectKey, FEntry>& Pair : Entries) for (const TObjectPtr<UObject>& Object : Pair.Value.Held) Meshes.Add(FObjectKey(Object.Get()));
	}

	// The packages of the meshes Kit's attachments need that are not in yet, asked for without waiting; into Loading, if given, those it
	// waits for.
	void Request(const UCSCityFacadeKit& Kit, TSet<FName>* Loading)
	{
		auto Need = [this, Loading](const TSoftObjectPtr<UStaticMesh>& Mesh)
		{
			if (Mesh.IsNull() || Mesh.Get()) return;
			const FSoftObjectPath Path = Mesh.ToSoftObjectPath();
			const FName Package(*Path.GetLongPackageName());
			// Came back without it: not to be had (the piece counts as not loading, as LoadSynchronous failing did).
			if (Package.IsNone() || Tried.Contains(Package)) return;
			if (Loading) Loading->Add(Package);
			if (FRequest* Known = Requests.Find(Package))
			{
				Known->Paths.AddUnique(Path);
				return;
			}
			FRequest& Request = Requests.Add(Package);
			Request.Paths.Add(Path);
			const int32 Id = LoadPackageAsync(Package.ToString(), FLoadPackageAsyncDelegate::CreateStatic(&FCSCityKitTablesCache::Loaded));
			// Back there and then (Loaded has run and taken the request off): nothing to wait for.
			if (FRequest* Started = Requests.Find(Package)) Started->Id = Id;
			else if (Loading) Loading->Remove(Package);
		};
		for (const FCSCityFacadeAttachment& Attachment : Kit.Attachments)
		{
			const UCSCityAttachmentProfile* Piece = Attachment.Piece.Get();
			if (!Piece) continue;
			Need(Piece->SourceMesh);
			if (const UCSCityAttachmentProfile* Support = Piece->Placement.Support.Get()) Need(Support->SourceMesh);
		}
	}

	// A package of an attachment's mesh back, with the meshes wanted from it or not: those who waited on it last hear of it a tick later and
	// ask again (an entry waiting has no tables of the revision it is asked at, so it is worked out then).
	static void Loaded(const FName& PackageName, UPackage*, EAsyncLoadingResult::Type)
	{
		FCSCityKitTablesCache& Cache = Get();
		FRequest Request;
		Cache.Requests.RemoveAndCopyValue(PackageName, Request);
		for (const FSoftObjectPath& Path : Request.Paths)
		{
			if (UObject* Mesh = Path.ResolveObject()) Cache.Arrived.AddUnique(TObjectPtr<UObject>(Mesh));
			else Cache.Tried.Add(PackageName);
		}
		for (TPair<FObjectKey, FEntry>& Pair : Cache.Entries)
		{
			FEntry& Entry = Pair.Value;
			if (Entry.Loading.Remove(PackageName) == 0 || Entry.Loading.Num() > 0) continue;
			Cache.Tell(Entry);
		}
	}

	// Whoever waited on an entry hears of it a tick later, out of the load: they build again.
	void Tell(FEntry& Entry)
	{
		for (TPair<FObjectKey, TFunction<void()>>& Waiter : Entry.Waiting) Ready.Add(MoveTemp(Waiter.Value));
		Entry.Waiting.Reset();
		if (Ready.Num() == 0 || bReadyScheduled) return;
		bReadyScheduled = true;
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
		{
			FCSCityKitTablesCache& Cache = Get();
			Cache.bReadyScheduled = false;
			TArray<TFunction<void()>> Calls = MoveTemp(Cache.Ready);
			for (TFunction<void()>& Call : Calls) if (Call) Call();
			return false;
		}));
	}

	TSharedPtr<const FFacadeKitTables> Find(const UCSCityFacadeKit& Kit, bool bWait, const UObject* Waiter, TFunction<void()> WhenReady)
	{
		const FObjectKey Key(&Kit);
		const uint64 Fingerprint = CSCityKitTables_Fingerprint(Kit);
		if (const FEntry* Known = Entries.Find(Key); Known && Known->Tables && Known->Fingerprint == Fingerprint && Known->Revision == Revision) return Known->Tables;
		TSet<FName> Loading;
		Request(Kit, &Loading);
		if (Loading.Num() > 0)
		{
			if (!bWait && !CSCityKitTables_MayWait())
			{
				FEntry& Entry = Entries.FindOrAdd(Key);
				Entry.Loading = MoveTemp(Loading);
				if (WhenReady) Entry.Waiting.Add(FObjectKey(Waiter), MoveTemp(WhenReady));
				return nullptr;
			}
			TArray<int32> Ids;
			for (const FName& Package : Loading) if (const FRequest* Request = Requests.Find(Package); Request && Request->Id != INDEX_NONE) Ids.Add(Request->Id);
			if (Ids.Num() > 0) FlushAsyncLoading(Ids);
		}
		// Everything loaded that is to be had: worked out from what is in, nothing loaded here, at the revision it was asked at.
		const uint32 At = Revision;
		const TSharedRef<FFacadeKitTables> Tables = MakeShared<FFacadeKitTables>();
		FFacadeKitShape& Shape = Tables->Shape;
		Shape = KitShape(Kit, /*bAttachments*/ false);
		if (Kit.Attachments.Num() > 0) Shape.Attach = AttachKit(Kit, Shape, nullptr, /*bLoad*/ false);
		Tables->Hash = HashKitShape(Kit, Shape);
		for (int32 Style = 0; Style <= FacadeCornerStyles; Style++) Tables->LeastSizes[Style] = FacadeLeastSize(Shape, ECSCityCornerStyle(Style));
		for (int32 Slot = 0; Slot < FacadeSlots; Slot++) if (Shape.bHas[Slot]) Tables->Meshes[Slot] = Kit.Module(Slot).Mesh.Get();
		// The attachments' meshes when they go on, as a write takes them.
		if (Shape.Attach.IsOn()) for (int32 Mesh = 0; Mesh < Shape.Attach.Meshes.Num() && Mesh < FacadeAttachSlots; Mesh++) Tables->Meshes[FacadeSlots + Mesh] = Shape.Attach.Meshes[Mesh];
		FEntry& Entry = Entries.FindOrAdd(Key);
		Entry.Fingerprint = Fingerprint;
		Entry.Revision = At;
		Entry.Tables = Tables;
		Entry.Loading.Reset();
		Entry.Held.Reset();
		auto Hold = [this, &Entry](UStaticMesh* Mesh)
		{
			if (!Mesh) return;
			Entry.Held.AddUnique(TObjectPtr<UObject>(Mesh));
			Meshes.Add(FObjectKey(Mesh));
		};
		for (UStaticMesh* Mesh : Tables->Meshes) Hold(Mesh);
		for (UStaticMesh* Mesh : Shape.Attach.Meshes) Hold(Mesh);
		// Whoever waited on it (asked while its meshes were on their way, then worked out by one that waited) hears of it too.
		if (Entry.Waiting.Num() > 0) Tell(Entry);
		return Tables;
	}
};
}

TSharedPtr<const FFacadeKitTables> FindKitTables(const UCSCityFacadeKit& Kit, const UObject* Waiter, TFunction<void()> WhenReady)
{
	return FCSCityKitTablesCache::Get().Find(Kit, /*bWait*/ false, Waiter, MoveTemp(WhenReady));
}

TSharedRef<const FFacadeKitTables> KitTablesNow(const UCSCityFacadeKit& Kit)
{
	return FCSCityKitTablesCache::Get().Find(Kit, /*bWait*/ true, nullptr, nullptr).ToSharedRef();
}

void PreloadKit(const UCSCityFacadeKit& Kit)
{
	FCSCityKitTablesCache::Get().Request(Kit, nullptr);
}

uint64 KitHash(const UCSCityFacadeKit& Kit)
{
	return KitTablesNow(Kit)->Hash;
}

bool FindKitBanks(const UCSCityFacadeKit& Kit, TConstArrayView<const UCSCityFacadeKit*> StyleKits, TArray<TSharedRef<const FFacadeKitTables>>& Out, const UObject* Waiter,
	TFunction<void()> WhenReady)
{
	Out.Reset();
	const TSharedPtr<const FFacadeKitTables> Own = FindKitTables(Kit, Waiter, WhenReady);
	bool bReady = Own.IsValid();
	const int32 NumStyles = FMath::Min(StyleKits.Num(), ACSCityFieldActor::MaxBuildingStyle);
	TArray<TSharedPtr<const FFacadeKitTables>, TInlineAllocator<16>> Styles;
	for (int32 Style = 0; Style < NumStyles; Style++)
	{
		const UCSCityFacadeKit* Used = StyleKits[Style];
		Styles.Add(Used && Used != &Kit ? FindKitTables(*Used, Waiter, WhenReady) : Own);
		bReady &= Styles.Last().IsValid();
	}
	if (!bReady) return false;
	Out.Add(Own.ToSharedRef());
	for (const TSharedPtr<const FFacadeKitTables>& Tables : Styles) Out.Add(Tables.ToSharedRef());
	return true;
}
}

void UCSCityFacadeKit::PostLoad()
{
	Super::PostLoad();
	// The meshes its attachments need, asked for a tick later (not from inside the load that brought the kit in) and loaded without waiting.
	if (HasAnyFlags(RF_ClassDefaultObject) || Attachments.Num() == 0) return;
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateWeakLambda(this, [this](float)
	{
		CSCity::PreloadKit(*this);
		return false;
	}));
}

#if WITH_EDITOR
void UCSCityFacadeKit::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Tells the tables (CSCity::FindKitTables) that it changed.
	Super::PostEditChangeProperty(PropertyChangedEvent);
	// A piece set or changed: its meshes asked for now, before a write wants them.
	CSCity::PreloadKit(*this);
}
#endif

namespace CSCity
{
namespace
{
// A name GetFacadeSlotNames gives a slot, or a part of one: an enumerator and that enumerator's own spelling, both written from the one
// token by CSCITY_KIT_SLOT_NAME, so that they cannot part.
template <typename EnumType>
struct TCSCityKitSlotName
{
	EnumType Value;
	const TCHAR* Name;
};

// Whether a table holds its enum's values from First on, each at its place: an enumerator moved, or one added or taken out before the
// table's last, breaks it; one added after the last breaks the count checked below (CSCityFacadeShared.ush's numbers, which
// CSCityFacade.cpp holds the enums to).
template <typename EnumType, int32 Num>
constexpr bool CSCityKitSlotNames_InOrder(const TCSCityKitSlotName<EnumType> (&Names)[Num], int32 First)
{
	for (int32 Index = 0; Index < Num; Index++) if (int32(Names[Index].Value) != First + Index) return false;
	return true;
}

#define CSCITY_KIT_SLOT_NAME(Enum, Name) { Enum::Name, TEXT(#Name) }
constexpr TCSCityKitSlotName<EFacadeSlot> CSCityKitSlotNames_Base[] = { CSCITY_KIT_SLOT_NAME(EFacadeSlot, Wall), CSCITY_KIT_SLOT_NAME(EFacadeSlot, Window),
	CSCITY_KIT_SLOT_NAME(EFacadeSlot, Door), CSCITY_KIT_SLOT_NAME(EFacadeSlot, Corner), CSCITY_KIT_SLOT_NAME(EFacadeSlot, Parapet), CSCITY_KIT_SLOT_NAME(EFacadeSlot, Roof),
	CSCITY_KIT_SLOT_NAME(EFacadeSlot, CornerInner), CSCITY_KIT_SLOT_NAME(EFacadeSlot, GroundWall), CSCITY_KIT_SLOT_NAME(EFacadeSlot, GroundWindow),
	CSCITY_KIT_SLOT_NAME(EFacadeSlot, RoofCorner), CSCITY_KIT_SLOT_NAME(EFacadeSlot, ParapetCorner), CSCITY_KIT_SLOT_NAME(EFacadeSlot, Soffit),
	CSCITY_KIT_SLOT_NAME(EFacadeSlot, Column), CSCITY_KIT_SLOT_NAME(EFacadeSlot, Plinth), CSCITY_KIT_SLOT_NAME(EFacadeSlot, PlinthCorner),
	CSCITY_KIT_SLOT_NAME(EFacadeSlot, Platform), CSCITY_KIT_SLOT_NAME(EFacadeSlot, Stair) };
// The corner styles after the kit's own (Auto, whose pieces are base slots).
constexpr TCSCityKitSlotName<ECSCityCornerStyle> CSCityKitSlotNames_Styles[] = { CSCITY_KIT_SLOT_NAME(ECSCityCornerStyle, Square),
	CSCITY_KIT_SLOT_NAME(ECSCityCornerStyle, Chamfer), CSCITY_KIT_SLOT_NAME(ECSCityCornerStyle, Round), CSCITY_KIT_SLOT_NAME(ECSCityCornerStyle, RoundLarge) };
constexpr TCSCityKitSlotName<EFacadeCornerPiece> CSCityKitSlotNames_Pieces[] = { CSCITY_KIT_SLOT_NAME(EFacadeCornerPiece, Corner),
	CSCITY_KIT_SLOT_NAME(EFacadeCornerPiece, Roof), CSCITY_KIT_SLOT_NAME(EFacadeCornerPiece, Parapet), CSCITY_KIT_SLOT_NAME(EFacadeCornerPiece, Plinth) };
constexpr TCSCityKitSlotName<EFacadePipePiece> CSCityKitSlotNames_Pipes[] = { CSCITY_KIT_SLOT_NAME(EFacadePipePiece, Straight),
	CSCITY_KIT_SLOT_NAME(EFacadePipePiece, Elbow), CSCITY_KIT_SLOT_NAME(EFacadePipePiece, Tee), CSCITY_KIT_SLOT_NAME(EFacadePipePiece, Bracket) };
#undef CSCITY_KIT_SLOT_NAME

// Each name at its enumerator's value, then the slots the tables name against CSCityFacade.h's four counts: FacadeBaseSlots (17),
// FacadeSlots (37: four corner styles of four pieces and the pipes' four after the base slots), FacadeAttachSlots (16), FacadeAllSlots (53).
static_assert(CSCityKitSlotNames_InOrder(CSCityKitSlotNames_Base, 0) && CSCityKitSlotNames_InOrder(CSCityKitSlotNames_Styles, 1)
	&& CSCityKitSlotNames_InOrder(CSCityKitSlotNames_Pieces, 0) && CSCityKitSlotNames_InOrder(CSCityKitSlotNames_Pipes, 0), "each name at its enumerator's value");
static_assert(int32(UE_ARRAY_COUNT(CSCityKitSlotNames_Base)) == FacadeBaseSlots, "a name for each of EFacadeSlot's slots");
static_assert(int32(UE_ARRAY_COUNT(CSCityKitSlotNames_Styles)) == FacadeCornerStyles
	&& FacadeBaseSlots + FacadeCornerStyles * int32(UE_ARRAY_COUNT(CSCityKitSlotNames_Pieces)) == FacadePipeSlot
	&& FacadePipeSlot + int32(UE_ARRAY_COUNT(CSCityKitSlotNames_Pipes)) == FacadeSlots, "the corner styles' pieces, then the pipes', fill the modules' slots");
static_assert(FacadeAttachSlots > 0 && FacadeSlots + FacadeAttachSlots == FacadeAllSlots, "the attachments' slots after the modules', to the last");

// The names in slot order: EFacadeSlot's at their values, a corner style's pieces where FacadeCornerSlot puts them (named style first,
// "SquareCorner"), the pipes' from FacadePipeSlot on ("PipeStraight"), the attachments' after the modules' ("Attachment0").
TArray<FName> CSCityKitSlotNames_Make()
{
	TArray<FName> Names;
	Names.SetNum(FacadeAllSlots);
	for (const TCSCityKitSlotName<EFacadeSlot>& Slot : CSCityKitSlotNames_Base) Names[int32(Slot.Value)] = FName(Slot.Name);
	for (const auto& Style : CSCityKitSlotNames_Styles) for (const auto& Piece : CSCityKitSlotNames_Pieces) Names[FacadeCornerSlot(Style.Value, Piece.Value)] = FName(*(FString(Style.Name) + Piece.Name));
	for (const TCSCityKitSlotName<EFacadePipePiece>& Piece : CSCityKitSlotNames_Pipes) Names[FacadePipeSlot + int32(Piece.Value)] = FName(*(FString(TEXT("Pipe")) + Piece.Name));
	for (int32 Attachment = 0; Attachment < FacadeAttachSlots; Attachment++) Names[FacadeSlots + Attachment] = FName(*FString::Printf(TEXT("Attachment%d"), Attachment));
	return Names;
}
}
}

TArray<FName> UCSCityFacadeKit::GetFacadeSlotNames()
{
	return CSCity::CSCityKitSlotNames_Make();
}
