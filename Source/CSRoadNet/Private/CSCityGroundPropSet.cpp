// A ground prop set made into the table the placement reads (CSCityGroundProps.h): the props, their terms sorted by group, for each of
// the 16 x 16 (type, dirt) the props a cell picks from, the types, and the hash of it all; and what CheckProps says of it.
#include "CSCityGroundProps.h"

#include "CSRoadNet.h"
#include "Engine/StaticMesh.h"
#include "Hash/xxhash.h"
#include "Misc/ScopeLock.h"

static_assert(int32(ECSCityPropMeasure::Dirt) + 1 == CSCity::GroundPropMeasures, "a measure added: append it, and widen GroundPropMeasures");
static_assert(int32(ECSCityPropZone::CrossingLanding) + 1 == CSCity::GroundPropZones, "a zone added: append it, and widen GroundPropZones");

namespace
{
// A measure's name, for what CheckProps says.
FString CSCityGroundProps_MeasureName(uint32 Measure)
{
	const UEnum* Enum = StaticEnum<ECSCityPropMeasure>();
	return Enum ? Enum->GetNameStringByValue(int64(Measure)) : FString::FromInt(int32(Measure));
}

// What is wrong with a set the placement's own table finds goes to the log, each once.
void CSCityGroundProps_LogOnce(const UCSCityGroundPropSet& Set, const TArray<FString>& Found)
{
	static FCriticalSection Lock;
	static TSet<FString> Logged;
	FScopeLock Scope(&Lock);
	for (const FString& Problem : Found)
	{
		const FString Line = FString::Printf(TEXT("%s: %s"), *Set.GetPathName(), *Problem);
		bool bLogged = false;
		Logged.Add(Line, &bLogged);
		if (!bLogged) UE_LOG(LogCSRoadNet, Warning, TEXT("%s"), *Line);
	}
}
}

namespace CSCity
{
FBox GroundPropBounds(const UCSCityGroundPropProfile& Profile)
{
	// The override as given (its IsValid is whatever the details panel left it), else the mesh's box as it is now.
	const FBox Box = Profile.bOverrideBounds ? FBox(Profile.Bounds.Min, Profile.Bounds.Max) : Profile.Mesh ? Profile.Mesh->GetBoundingBox() : FBox(ForceInit);
	if (!Box.IsValid) return Box;
	// Turned as the facade's and the ground's modules are (CSCityGround.cpp): a turn takes (x, y) to (-y, x).
	FBox Out(ForceInit);
	for (const FVector& Corner : { Box.Min, Box.Max, FVector(Box.Min.X, Box.Max.Y, Box.Min.Z), FVector(Box.Max.X, Box.Min.Y, Box.Max.Z) })
	{
		FVector P = Corner;
		for (int32 Turn = 0; Turn < (Profile.QuarterTurns & 3); Turn++) P = FVector(-P.Y, P.X, P.Z);
		Out += P;
	}
	return Out;
}

float GroundPropScore(TConstArrayView<FGroundPropTerm> Terms, uint32 Zones, ECSCityPropZone Zone, const FGroundPropMeasures& Measures, uint32 Available)
{
	if ((Zones & GroundPropZoneBit(Zone)) == 0) return 0.0f;
	// Through the terms in their order: each group's product, the best group's so far.
	float Best = 0.0f;
	float Product = 1.0f;
	for (int32 Index = 0; Index < Terms.Num(); Index++)
	{
		const FGroundPropTerm& Term = Terms[Index];
		if (Index > 0 && Term.bGroupStart)
		{
			Best = FMath::Max(Best, Product);
			Product = 1.0f;
		}
		if (Term.Measure < uint32(GroundPropMeasures) && (Available & (1u << Term.Measure)) != 0) Product *= GroundPropTrapezoid(Measures.Values[Term.Measure], Term.Range.X, Term.Range.Y, Term.Range.Z, Term.Range.W);
	}
	return FMath::Max(Best, Product);
}

TConstArrayView<int32> FGroundPropTable::Bucket(int32 Type, int32 Dirt) const
{
	if (Type < 0 || Type >= GroundPropTags || Dirt < 0 || Dirt >= GroundPropTags) return TConstArrayView<int32>();
	const FGroundPropBucket& Run = Buckets[Type * GroundPropTags + Dirt];
	return TConstArrayView<int32>(PickProps.GetData() + Run.First, Run.Count);
}

int32 FGroundPropTable::Pick(int32 Type, int32 Dirt, float U) const
{
	if (Type < 0 || Type >= GroundPropTags || Dirt < 0 || Dirt >= GroundPropTags) return INDEX_NONE;
	const FGroundPropBucket& Run = Buckets[Type * GroundPropTags + Dirt];
	if (Run.Count == 0) return INDEX_NONE;
	for (int32 Index = Run.First; Index < Run.First + Run.Count - 1; Index++) if (U < PickUpTo[Index]) return PickProps[Index];
	return PickProps[Run.First + Run.Count - 1];
}

float FGroundPropTable::Score(int32 Prop, ECSCityPropZone Zone, const FGroundPropMeasures& Measures, uint32 Available) const
{
	if (!Props.IsValidIndex(Prop)) return 0.0f;
	const FGroundProp& Row = Props[Prop];
	return GroundPropScore(TConstArrayView<FGroundPropTerm>(Terms.GetData() + Row.FirstTerm, Row.NumTerms), Row.Zones, Zone, Measures, Available);
}

FGroundPropCell FGroundPropTable::ResolveCell(float Type, float Density, float Dirt, int32 BuildingStyle) const
{
	FGroundPropCell Out;
	bool bAuto = false;
	if (Type >= 0.0f) Out.Type = GroundPropTag(Type);
	else if (StyleTypes.IsValidIndex(BuildingStyle) && StyleTypes[BuildingStyle] >= 0) Out.Type = StyleTypes[BuildingStyle];
	else
	{
		Out.Type = AutoType;
		bAuto = true;
	}
	const FGroundPropTypeRow& Row = Types[FMath::Clamp(Out.Type, 0, GroundPropTags - 1)];
	Out.Density = Density >= 0.0f ? Density : bAuto ? AutoDensity : Row.DefaultDensity;
	Out.Dirt = Dirt >= 0.0f ? Dirt : Row.DefaultDirtiness;
	return Out;
}

FGroundPropTable GroundPropTable(const UCSCityGroundPropSet& Set, TArray<FString>* Problems)
{
	FGroundPropTable Out;
	TArray<FString> Found;
	auto Problem = [&Found](const FString& Text) { Found.Add(Text); };

	// The types, by tag.
	if (Set.Types.Num() > GroundPropTags) Problem(FString::Printf(TEXT("Types has %d entries: the field paints 0..15, the rest are never used"), Set.Types.Num()));
	for (int32 Type = 0; Type < FMath::Min(Set.Types.Num(), GroundPropTags); Type++)
	{
		const FCSCityGroundPropType& In = Set.Types[Type];
		FGroundPropTypeRow& Row = Out.Types[Type];
		Row.bDefined = true;
		Row.AttemptsPerM2 = FMath::Max(In.AttemptsPerM2, 0.0f);
		Row.DefaultDensity = FMath::Clamp(In.DefaultDensity, 0.0f, 1.0f);
		Row.DefaultDirtiness = float(FMath::Clamp(In.DefaultDirtiness, 0, GroundPropTags - 1));
		Row.BuildingClearance = FMath::Max(In.BuildingClearance, 0.0f);
		Row.RoadClearance = FMath::Max(In.RoadClearance, 0.0f);
	}
	auto TypeName = [&Set](int32 Type) { return Set.Types.IsValidIndex(Type) && !Set.Types[Type].Name.IsNone() ? Set.Types[Type].Name.ToString() : FString(TEXT("unnamed")); };
	// What the field may be left to: nothing, or a type of the set.
	auto Usable = [&Out](int32 Type) { return Type == 0 || (Type > 0 && Type < GroundPropTags && Out.Types[Type].bDefined); };
	Out.CandidatePitch = FMath::Max(Set.CandidatePitch, 25.0f);
	Out.Seed = Set.Seed;
	Out.AutoDensity = FMath::Clamp(Set.AutoDensity, 0.0f, 1.0f);
	Out.AutoType = Set.AutoType;
	if (!Usable(Out.AutoType))
	{
		Problem(FString::Printf(TEXT("AutoType %d is not in Types: nothing where the field and the building style say nothing"), Set.AutoType));
		Out.AutoType = 0;
	}
	for (int32 Style = 0; Style < Set.StyleTypes.Num(); Style++)
	{
		int32 Type = Set.StyleTypes[Style];
		if (Type >= 0 && !Usable(Type))
		{
			Problem(FString::Printf(TEXT("StyleTypes[%d] is %d, not in Types: AutoType there"), Style, Type));
			Type = -1;
		}
		Out.StyleTypes.Add(FMath::Max(Type, -1));
	}

	// The props, in the set's order.
	TSet<const UCSCityGroundPropProfile*> Seen;
	for (int32 Entry = 0; Entry < Set.Props.Num(); Entry++)
	{
		const UCSCityGroundPropProfile* Profile = Set.Props[Entry];
		if (!Profile)
		{
			Problem(FString::Printf(TEXT("Props[%d] is empty"), Entry));
			continue;
		}
		const FString Name = Profile->GetName();
		bool bTwice = false;
		Seen.Add(Profile, &bTwice);
		if (bTwice)
		{
			Problem(Name + TEXT(": listed twice; the second is left out"));
			continue;
		}
		if (!Profile->Mesh)
		{
			Problem(Name + TEXT(": no mesh"));
			continue;
		}
		const FBox Bounds = GroundPropBounds(*Profile);
		if (!Bounds.IsValid || Bounds.Max.X <= Bounds.Min.X || Bounds.Max.Y <= Bounds.Min.Y)
		{
			Problem(Name + (Profile->bOverrideBounds ? TEXT(": Bounds has no footprint") : TEXT(": its mesh has no footprint")));
			continue;
		}
		uint32 Served = 0;
		for (const int32 Type : Profile->Types)
		{
			if (Type < 1 || Type >= GroundPropTags) Problem(FString::Printf(TEXT("%s: type %d is not one of 1..15"), *Name, Type));
			else if (!Out.Types[Type].bDefined) Problem(FString::Printf(TEXT("%s: type %d is not in the set's Types"), *Name, Type));
			else Served |= 1u << Type;
		}
		if (Served == 0)
		{
			Problem(Name + TEXT(": serves no type of the set"));
			continue;
		}
		const int32 Dirtiness = FMath::Clamp(Profile->Dirtiness, 0, GroundPropTags - 1);
		const int32 MaxDirtiness = FMath::Clamp(Profile->MaxDirtiness, 0, GroundPropTags - 1);
		if (Dirtiness > MaxDirtiness)
		{
			Problem(FString::Printf(TEXT("%s: Dirtiness %d is above MaxDirtiness %d"), *Name, Profile->Dirtiness, Profile->MaxDirtiness));
			continue;
		}
		if (!(Profile->Weight > 0.0f))
		{
			Problem(Name + TEXT(": weight 0, never picked"));
			continue;
		}
		FGroundProp& Prop = Out.Props.AddDefaulted_GetRef();
		Prop.Profile = Profile;
		Prop.Mesh = Profile->Mesh;
		Prop.Entry = Entry;
		Prop.Turns = Profile->QuarterTurns & 3;
		Prop.Bounds = Bounds;
		Prop.FootprintM2 = (Bounds.Max.X - Bounds.Min.X) * (Bounds.Max.Y - Bounds.Min.Y) / 10000.0;
		Prop.Types = Served;
		Prop.Dirtiness = Dirtiness;
		Prop.MaxDirtiness = MaxDirtiness;
		Prop.Weight = Profile->Weight;
		Prop.Clearance = FMath::Max(Profile->Clearance, 0.0f);
		Prop.ZOffset = Profile->ZOffset;
		Prop.MinSameSpacing = FMath::Max(Profile->MinSameSpacing, 0.0f);
		Prop.Facing = Profile->Facing;
		Prop.YawJitter = FMath::Clamp(Profile->YawJitter, 0.0f, 180.0f);
		Prop.Layer = Profile->Layer >= 0 ? Profile->Layer : Prop.FootprintM2 >= GroundPropBigM2 ? 0 : Prop.FootprintM2 >= GroundPropBinM2 ? 1 : 2;
		Prop.Zones = uint32(Profile->Zones) & ((1u << GroundPropZones) - 1u);
		if (Prop.Zones == 0) Problem(Name + TEXT(": allowed in no zone, never placed"));
		else if ((Prop.Zones & GroundPropZoneBit(GroundPropZoneV1)) == 0) Problem(Name + TEXT(": not allowed in Forecourt, the only zone v1 places in: not placed yet"));
		if (!Profile->SpacingGroup.IsNone())
		{
			Prop.SpacingGroup = Out.SpacingGroups.AddUnique(Profile->SpacingGroup);
			Prop.GroupSpacing = FMath::Max(Profile->GroupSpacing, 0.0f);
		}

		// Its terms sorted by group, in the order given within one, the first of each marked.
		TArray<FCSCityPropTerm> Terms;
		TArray<FString> Inert;
		for (int32 Index = 0; Index < Profile->Terms.Num(); Index++)
		{
			const FCSCityPropTerm& Term = Profile->Terms[Index];
			const uint32 Measure = uint32(Term.Measure);
			if (Measure >= uint32(GroundPropMeasures))
			{
				Problem(FString::Printf(TEXT("%s: term %d measures nothing known; left out"), *Name, Index));
				continue;
			}
			if (!FMath::IsFinite(Term.A) || !FMath::IsFinite(Term.B) || !FMath::IsFinite(Term.C) || !FMath::IsFinite(Term.D))
			{
				Problem(FString::Printf(TEXT("%s: term %d is not a number; left out"), *Name, Index));
				continue;
			}
			if (!(Term.A <= Term.B && Term.B <= Term.C && Term.C <= Term.D)) Problem(FString::Printf(TEXT("%s: term %d (%s) is not A <= B <= C <= D"), *Name, Index, *CSCityGroundProps_MeasureName(Measure)));
			if ((GroundPropMeasuresV1 & (1u << Measure)) == 0) Inert.AddUnique(CSCityGroundProps_MeasureName(Measure));
			Terms.Add(Term);
		}
		Terms.StableSort([](const FCSCityPropTerm& Left, const FCSCityPropTerm& Right) { return Left.Group < Right.Group; });
		Prop.FirstTerm = Out.Terms.Num();
		Prop.NumTerms = Terms.Num();
		for (int32 Index = 0; Index < Terms.Num(); Index++)
		{
			FGroundPropTerm& Packed = Out.Terms.AddDefaulted_GetRef();
			Packed.Range = FVector4f(Terms[Index].A, Terms[Index].B, Terms[Index].C, Terms[Index].D);
			Packed.Measure = uint32(Terms[Index].Measure);
			Packed.Group = Terms[Index].Group;
			Packed.bGroupStart = Index == 0 || Terms[Index].Group != Terms[Index - 1].Group;
		}
		if (Inert.Num() == 0) continue;
		Problem(FString::Printf(TEXT("%s: its terms on %s have no source yet and count 1"), *Name, *FString::Join(Inert, TEXT(", "))));
		// A group of nothing else scores 1 everywhere, and the prop with it.
		for (int32 First = 0; First < Terms.Num();)
		{
			int32 End = First + 1;
			while (End < Terms.Num() && Terms[End].Group == Terms[First].Group) End++;
			bool bLive = false;
			for (int32 Index = First; Index < End; Index++) bLive |= (GroundPropMeasuresV1 & GroundPropMeasureBit(Terms[Index].Measure)) != 0;
			if (!bLive) Problem(FString::Printf(TEXT("%s: group %d has only such terms, so for now it scores 1 everywhere"), *Name, Terms[First].Group));
			First = End;
		}
	}

	// The buckets: for each type and dirt the props that match, else the type's props whose dirt range is nearest, the cleaner side on a
	// tie. Type 0 is nothing.
	for (const FGroundProp& Prop : Out.Props) for (int32 Type = 1; Type < GroundPropTags; Type++) Out.Types[Type].bHasProps |= (Prop.Types & (1u << Type)) != 0;
	for (int32 Type = 0; Type < GroundPropTags; Type++)
	{
		const uint32 Bit = 1u << Type;
		for (int32 Dirt = 0; Dirt < GroundPropTags; Dirt++)
		{
			FGroundPropBucket& Run = Out.Buckets[Type * GroundPropTags + Dirt];
			Run.First = Out.PickProps.Num();
			if (Type == 0) continue;
			TArray<int32, TInlineAllocator<16>> Match;
			for (int32 Index = 0; Index < Out.Props.Num(); Index++)
			{
				const FGroundProp& Prop = Out.Props[Index];
				if ((Prop.Types & Bit) != 0 && Dirt >= Prop.Dirtiness && Dirt <= Prop.MaxDirtiness) Match.Add(Index);
			}
			if (Match.Num() == 0)
			{
				// How far a range is from the dirt, and whether it lies below it (cleaner).
				auto Gap = [Dirt](const FGroundProp& Prop) { return Prop.MaxDirtiness < Dirt ? Dirt - Prop.MaxDirtiness : Prop.Dirtiness - Dirt; };
				int32 Nearest = MAX_int32;
				bool bBelow = false;
				for (const FGroundProp& Prop : Out.Props)
				{
					if ((Prop.Types & Bit) == 0) continue;
					const bool bPropBelow = Prop.MaxDirtiness < Dirt;
					if (Gap(Prop) < Nearest || (Gap(Prop) == Nearest && bPropBelow && !bBelow))
					{
						Nearest = Gap(Prop);
						bBelow = bPropBelow;
					}
				}
				for (int32 Index = 0; Index < Out.Props.Num(); Index++)
				{
					const FGroundProp& Prop = Out.Props[Index];
					if ((Prop.Types & Bit) != 0 && Gap(Prop) == Nearest && (Prop.MaxDirtiness < Dirt) == bBelow) Match.Add(Index);
				}
			}
			double Total = 0.0;
			for (const int32 Index : Match) Total += Out.Props[Index].Weight;
			double UpTo = 0.0;
			for (int32 K = 0; K < Match.Num(); K++)
			{
				UpTo += Out.Props[Match[K]].Weight;
				Out.PickProps.Add(Match[K]);
				Out.PickUpTo.Add(K + 1 == Match.Num() ? 1.0f : float(UpTo / Total));
			}
			Run.Count = Match.Num();
		}
	}
	for (int32 Type = 1; Type < GroundPropTags; Type++)
	{
		const FGroundPropTypeRow& Row = Out.Types[Type];
		if (!Row.bDefined) continue;
		if (!Row.bHasProps) Problem(FString::Printf(TEXT("type %d (%s) has no meshes: nothing is placed where it is painted"), Type, *TypeName(Type)));
		const double Odds = double(Row.AttemptsPerM2) * FMath::Square(double(Out.CandidatePitch) / 100.0);
		if (Odds > 1.0) Problem(FString::Printf(TEXT("type %d (%s): AttemptsPerM2 x CandidatePitch^2 is %.2f tries a candidate, which has one: a density over %.2f adds nothing"), Type, *TypeName(Type), Odds, 1.0 / Odds));
	}

	// The hash of what the placement reads: the buckets and the picks' shares follow from the props and are left out; so are the
	// types' names and map colours, and the props' clusters and LingerEmit, which nothing reads yet.
	FXxHash64Builder Hash;
	for (const FGroundPropTypeRow& Row : Out.Types)
	{
		const float Values[] = { Row.bDefined ? 1.0f : 0.0f, Row.AttemptsPerM2, Row.DefaultDensity, Row.DefaultDirtiness, Row.BuildingClearance, Row.RoadClearance };
		Hash.Update(Values, sizeof(Values));
	}
	const int32 Numbers[] = { Out.Props.Num(), Out.Terms.Num(), Out.StyleTypes.Num(), Out.AutoType, Out.Seed };
	Hash.Update(Numbers, sizeof(Numbers));
	const float Scalars[] = { Out.AutoDensity, Out.CandidatePitch };
	Hash.Update(Scalars, sizeof(Scalars));
	Hash.Update(Out.StyleTypes.GetData(), Out.StyleTypes.Num() * sizeof(int32));
	for (const FGroundProp& Prop : Out.Props)
	{
		Hash.Update(&Prop.Mesh, sizeof(Prop.Mesh));
		// Not the FBox whole: what pads it is anything.
		for (const FVector& Corner : { Prop.Bounds.Min, Prop.Bounds.Max }) Hash.Update(&Corner, sizeof(Corner));
		const int32 Ints[] = { Prop.Turns, int32(Prop.Types), Prop.Dirtiness, Prop.MaxDirtiness, int32(Prop.Facing), Prop.Layer, int32(Prop.Zones), Prop.SpacingGroup, Prop.FirstTerm, Prop.NumTerms };
		const float Floats[] = { Prop.Weight, Prop.Clearance, Prop.ZOffset, Prop.MinSameSpacing, Prop.YawJitter, Prop.GroupSpacing };
		Hash.Update(Ints, sizeof(Ints));
		Hash.Update(Floats, sizeof(Floats));
	}
	for (const FGroundPropTerm& Term : Out.Terms)
	{
		const uint32 Ints[] = { Term.Measure, Term.bGroupStart ? 1u : 0u };
		Hash.Update(&Term.Range, sizeof(Term.Range));
		Hash.Update(Ints, sizeof(Ints));
	}
	Out.Hash = Hash.Finalize().Hash;

	if (Problems) Problems->Append(Found);
	else if (Found.Num() > 0) CSCityGroundProps_LogOnce(Set, Found);
	return Out;
}

uint64 GroundPropSetHash(const UCSCityGroundPropSet& Set)
{
	return GroundPropTable(Set).Hash;
}
}

void UCSCityGroundPropSet::CheckProps()
{
	Problems.Reset();
	CSCity::GroundPropTable(*this, &Problems);
	for (const FString& Problem : Problems) UE_LOG(LogCSRoadNet, Warning, TEXT("%s: %s"), *GetName(), *Problem);
	if (Problems.Num() == 0) UE_LOG(LogCSRoadNet, Display, TEXT("%s: every prop can be placed"), *GetName());
}
