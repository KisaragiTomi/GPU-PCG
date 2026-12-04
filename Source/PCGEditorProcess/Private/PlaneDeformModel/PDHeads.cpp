#include "PlaneDeformModel/PDHeads.h"

#include "Dom/JsonObject.h"
#include "GlobalShader.h"
#include "PlaneDeformModel/PDModelPackage.h"
#include "PlaneDeformModel/PDTerrain.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

namespace PlaneDeformModel
{
	BEGIN_SHADER_PARAMETER_STRUCT(FSampleParameters, )
		SHADER_PARAMETER(FIntVector, Crop)
		SHADER_PARAMETER(FIntVector, Lo)
		SHADER_PARAMETER(FVector3f, Origin)
		SHADER_PARAMETER(float, Voxel)
		SHADER_PARAMETER(FIntPoint, GridSize)
		SHADER_PARAMETER(int32, Margin)
		SHADER_PARAMETER(FVector4f, Region)
		SHADER_PARAMETER(FVector2f, LiftRange)
		SHADER_PARAMETER(float, InverseTemperature)
		SHADER_PARAMETER(uint32, Seed)
		SHADER_PARAMETER(uint32, InputCount)
		SHADER_PARAMETER(uint32, MaxPicks)
		SHADER_PARAMETER(float, Extent)
		SHADER_PARAMETER(int32, Resolution)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float>, Heat)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Columns0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, EdgeMask)
		SHADER_PARAMETER(uint32, UseCoverageColumns)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CoverageColumns)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, Keys)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Stats)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, PartialSums)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float2>, TopIn)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float2>, TopOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Picks)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, PickLogProb)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PickCount)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, EdgeBox)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, EdgeTurn)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, Field)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, EdgeOut)
	END_SHADER_PARAMETER_STRUCT()

	BEGIN_SHADER_PARAMETER_STRUCT(FHeadParameters, )
		SHADER_PARAMETER(FIntVector, Crop)
		SHADER_PARAMETER(FIntVector, Lo)
		SHADER_PARAMETER(FVector3f, Origin)
		SHADER_PARAMETER(float, Voxel)
		SHADER_PARAMETER(float, Extent)
		SHADER_PARAMETER(int32, Resolution)
		SHADER_PARAMETER(uint32, Count)
		SHADER_PARAMETER(uint32, OffsetRow)
		SHADER_PARAMETER(float, ScoreScale)
		SHADER_PARAMETER(float, PriorWeight)
		SHADER_PARAMETER(float, GainWeight)
		SHADER_PARAMETER(float, RedundancyWeight)
		SHADER_PARAMETER(int32, UseCountBuffer)
		SHADER_PARAMETER(int32, CriticSet)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float>, Input)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float>, Features)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, Picks)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PickLogProb)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, PickCount)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PoseW0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PoseB0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PoseW1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PoseB1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PoseW2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PoseB2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, ClassEmbedding)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, ContactW0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, ContactB0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, ContactW1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, ContactB1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, AssetContacts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, AssetFrames)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, Members)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, Field)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<PDRow>, Candidates)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, CandidateInfo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<PDRow>, CriticPoses)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CriticCount)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PlanePoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PlaneNormals)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PlaneQ)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PlaneContacts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, BodyPoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, BodyQ)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PointW0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PointB0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PointW1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PointB1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PointW2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, PointB2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, BodyW0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, BodyB0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, BodyW1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, BodyB1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, BodyW2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, BodyB2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, CriticEmbedding)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, HeadW0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, HeadB0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, HeadW1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, HeadB1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, HeadW2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, HeadB2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, SetW0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, SetB0)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, SetW1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, SetB1)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, SetW2)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, SetB2)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, PlanePartial)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float>, BodyPartial)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, CriticOut)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Order)
	END_SHADER_PARAMETER_STRUCT()

#define PD_MODEL_SHADER(Name, Parameters, File, Entry) \
	class Name : public FGlobalShader \
	{ \
		DECLARE_GLOBAL_SHADER(Name); \
		SHADER_USE_PARAMETER_STRUCT(Name, FGlobalShader); \
		using FParameters = Parameters; \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform, ERHIFeatureLevel::SM6); } \
	}; \
	IMPLEMENT_GLOBAL_SHADER(Name, "/Plugin/PCGPlugins/Shaders/Private/PlaneDeformModel/" File, Entry, SF_Compute);

	PD_MODEL_SHADER(FPDEdgeMaskCS, FSampleParameters, "PDSample.usf", "EdgeMaskCS")
	PD_MODEL_SHADER(FPDKeysCS, FSampleParameters, "PDSample.usf", "KeysCS")
	PD_MODEL_SHADER(FPDSumCS, FSampleParameters, "PDSample.usf", "SumCS")
	PD_MODEL_SHADER(FPDTopKCS, FSampleParameters, "PDSample.usf", "TopKCS")
	PD_MODEL_SHADER(FPDFinalizeCS, FSampleParameters, "PDSample.usf", "FinalizeCS")
	PD_MODEL_SHADER(FPDPoseHeadCS, FHeadParameters, "PDHeads.usf", "PoseHeadCS")
	PD_MODEL_SHADER(FPDCriticPlaneCS, FHeadParameters, "PDHeads.usf", "CriticPlaneCS")
	PD_MODEL_SHADER(FPDCriticBodyCS, FHeadParameters, "PDHeads.usf", "CriticBodyCS")
	PD_MODEL_SHADER(FPDCriticHeadCS, FHeadParameters, "PDHeads.usf", "CriticHeadCS")
	PD_MODEL_SHADER(FPDRankCS, FHeadParameters, "PDHeads.usf", "RankCS")
#undef PD_MODEL_SHADER

	namespace
	{
		constexpr int32 Classes = 10, GridDeflections = 39, PlanePoints = 512, BodyPoints = 256, Chunk = 16;

		template<typename TShader, typename TParameters>
		void AddPass(FRDGBuilder& Graph, const TCHAR* Name, const TParameters& Base, FIntVector Groups)
		{
			if (Groups.X <= 0 || Groups.Y <= 0 || Groups.Z <= 0) return;
			TShaderMapRef<TShader> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			TParameters* P = Graph.AllocParameters<TParameters>();
			*P = Base;
			FComputeShaderUtils::AddPass(Graph, RDG_EVENT_NAME("PlaneDeformModel.%s", Name), ERDGPassFlags::Compute, Shader, P, Groups);
		}

		/** constants.<Key> of the manifest (dotted path; array index as a path element). */
		double Constant(const FPackage& Package, const FString& Path, double Default)
		{
			TArray<FString> Parts;
			Path.ParseIntoArray(Parts, TEXT("."));
			const TSharedPtr<FJsonObject>* Object;
			if (!Package.Manifest.IsValid() || !Package.Manifest->TryGetObjectField(TEXT("constants"), Object)) return Default;
			TSharedPtr<FJsonValue> Value = MakeShared<FJsonValueObject>(*Object);
			for (const FString& Part : Parts)
			{
				if (Value->Type == EJson::Object) Value = Value->AsObject()->TryGetField(Part);
				else if (Value->Type == EJson::Array && Part.IsNumeric() && Value->AsArray().IsValidIndex(FCString::Atoi(*Part))) Value = Value->AsArray()[FCString::Atoi(*Part)];
				else return Default;
				if (!Value.IsValid()) return Default;
			}
			double Number = Default;
			return Value->TryGetNumber(Number) ? Number : Default;
		}

		/** First row of the offset outputs in the pose layer (pose_keys / pose_widths of the contract). */
		uint32 OffsetRow(const FPackage& Package)
		{
			const TSharedPtr<FJsonObject>* Object;
			uint32 Row = 619;
			if (!Package.Manifest.IsValid() || !Package.Manifest->TryGetObjectField(TEXT("constants"), Object)) return Row;
			const TArray<TSharedPtr<FJsonValue>>* Keys;
			const TArray<TSharedPtr<FJsonValue>>* Widths;
			if (!(*Object)->TryGetArrayField(TEXT("pose_keys"), Keys) || !(*Object)->TryGetArrayField(TEXT("pose_widths"), Widths)) return Row;
			Row = 0;
			for (int32 I = 0; I < Keys->Num() && I < Widths->Num(); ++I)
			{
				if ((*Keys)[I]->AsString() == TEXT("offset")) return Row;
				Row += uint32((*Widths)[I]->AsNumber());
			}
			return 619;
		}

		FRDGBufferSRVRef Raw(FRDGBuilder& Graph, const FPackage& Package, const TCHAR* Name, int32 Width = 0)
		{
			return Graph.CreateSRV(Package.RegisterArray(Graph, Name, Width));
		}

		FHeadParameters HeadParameters(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Field, const FIntVector& Lo)
		{
			FHeadParameters P;
			P.Crop = FIntVector(FTileTerrain::CropX, FTileTerrain::CropY, FTileTerrain::CropZ);
			P.Lo = Lo;
			P.Origin = Terrain.Origin;
			P.Voxel = FTileTerrain::Voxel;
			P.Extent = float(Terrain.Extent);
			P.Resolution = Terrain.Extent+1;
			P.OffsetRow = OffsetRow(Package);
			P.ScoreScale = float(Constant(Package, TEXT("critic_score_scale"), 2.2947440147399902));
			P.PriorWeight = float(Constant(Package, TEXT("decode.rule_prior_weight"), .25));
			P.GainWeight = float(Constant(Package, TEXT("decode.rule_gain_weight"), 1.));
			P.RedundancyWeight = float(Constant(Package, TEXT("decode.rule_redundancy_weight"), 1.));
			P.AssetContacts = Raw(Graph, Package, TEXT("asset/contacts"), 3);
			P.AssetFrames = Raw(Graph, Package, TEXT("asset/frames"));
			P.Members = Raw(Graph, Package, TEXT("asset/members"));
			P.Field = Graph.CreateSRV(Field);
			return P;
		}
	}

	TArray<FVector3d> GridOffsetsDegrees()
	{
		constexpr double Limit = 7.5, TiltStep = 3.75, TwistStep = 7.5;
		TArray<double> Twists = {0.};
		for (double Offset = TwistStep; Offset < Limit-1e-4; Offset += TwistStep) Twists.Append({-Offset, Offset});
		Twists.Append({-Limit, Limit});
		const int32 Count = FMath::FloorToInt32(Limit/TiltStep+1e-4);
		TArray<FVector3d> Out;
		for (double Twist : Twists)
			for (int32 J = -Count; J <= Count; ++J)
				for (int32 I = -Count; I <= Count; ++I)
					if (FMath::Sqrt(double(I*I+J*J))*TiltStep <= Limit+1e-4) Out.Add(FVector3d(I*TiltStep, J*TiltStep, Twist));
		return Out;
	}

	FMatrix44d RelativeMatrix(const FVector3d& A)
	{
		const double Theta = FVector2d(A.X, A.Y).Length();
		const double Sinc = Theta > 1e-12 ? FMath::Sin(Theta)/Theta : 1.;
		const FVector3d N(A.X*Sinc, A.Y*Sinc, FMath::Cos(Theta));
		const FVector2d UpXY(-FMath::Sin(A.Z), FMath::Cos(A.Z));
		const FVector3d Up = FVector3d(UpXY.X, UpXY.Y, -(UpXY.X*N.X+UpXY.Y*N.Y)/N.Z).GetSafeNormal();
		const FVector3d T = FVector3d::CrossProduct(Up, N);
		FMatrix44d M = FMatrix44d::Identity;
		for (int32 R = 0; R < 3; ++R)
		{
			M.M[R][0] = T[R];
			M.M[R][1] = Up[R];
			M.M[R][2] = N[R];
		}
		return M;
	}

	FRDGBufferRef AddEdgeMask(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Field)
	{
		// Per class: its geo's collision box in UE local metres relative to the contact, and the 39 grid turns R_k A^T.
		const FArray* ColLo = Package.Find(TEXT("rules/col_lo"));
		const FArray* ColHi = Package.Find(TEXT("rules/col_hi"));
		const FArray* Contacts = Package.Find(TEXT("asset/contacts"));
		const FArray* Frames = Package.Find(TEXT("asset/frames"));
		const FArray* Members = Package.Find(TEXT("asset/members"));
		check(ColLo && ColHi && Contacts && Frames && Members);
		const TArray<FVector3d> Grid = GridOffsetsDegrees();
		TArray<FVector4f> Boxes, Turns;
		for (int32 Class = 0; Class < Classes; ++Class)
		{
			const int32 Geo = Members->View<int32>()[Class];
			auto V3 = [](const FArray* A, int32 I) { return FVector3d(A->View<float>()[3*I], A->View<float>()[3*I+1], A->View<float>()[3*I+2]); };
			const FVector3d Lo = V3(ColLo, Geo), Hi = V3(ColHi, Geo), Mid = (Lo+Hi)*.5, Half = (Hi-Lo)*.5;
			// mid @ C^T with C = [[1,0,0],[0,0,-1],[0,1,0]] (Godot local -> UE local); |C| permutes the half extents.
			const FVector3d Centre = FVector3d(Mid.X, -Mid.Z, Mid.Y)-V3(Contacts, Geo);
			const FVector3d HalfUe(Half.X, Half.Z, Half.Y);
			Boxes.Add(FVector4f(FVector3f(Centre), float(Centre.Length()+HalfUe.Length())));
			Boxes.Add(FVector4f(FVector3f(HalfUe), 0));
			FMatrix44d A = FMatrix44d::Identity;
			for (int32 R = 0; R < 3; ++R)
				for (int32 C = 0; C < 3; ++C) A.M[R][C] = Frames->View<float>()[9*Geo+3*R+C];
			for (const FVector3d& Degrees : Grid)
			{
				const FMatrix44d Rel = RelativeMatrix(FVector3d(FMath::DegreesToRadians(Degrees.X), FMath::DegreesToRadians(Degrees.Y), FMath::DegreesToRadians(Degrees.Z)));
				for (int32 R = 0; R < 3; ++R)
				{
					FVector4f Row(0, 0, 0, 0);
					for (int32 C = 0; C < 3; ++C)
					{
						double S = 0;
						for (int32 K = 0; K < 3; ++K) S += Rel.M[R][K]*A.M[C][K];          // (Rel A^T)[R][C]
						Row[C] = float(S);
					}
					Turns.Add(Row);
				}
			}
		}
		const int32 Columns = Terrain.Shape.X*Terrain.Shape.Y;
		FRDGBufferRef Out = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, Classes*Columns), TEXT("PD.EdgeMask"));
		FSampleParameters P;
		P.Origin = Terrain.Origin;
		P.Voxel = FTileTerrain::Voxel;
		P.GridSize = FIntPoint(Terrain.Shape.X, Terrain.Shape.Y);
		P.Extent = float(Terrain.Extent);
		P.Resolution = Terrain.Extent+1;
		P.EdgeBox = Graph.CreateSRV(CreateStructuredBuffer(Graph, TEXT("PD.EdgeBox"), Boxes));
		P.EdgeTurn = Graph.CreateSRV(CreateStructuredBuffer(Graph, TEXT("PD.EdgeTurn"), Turns));
		P.Field = Graph.CreateSRV(Field);
		P.EdgeOut = Graph.CreateUAV(Out);
		AddPass<FPDEdgeMaskCS>(Graph, TEXT("EdgeMask"), P, FIntVector(FMath::DivideAndRoundUp(Columns, 64), Classes, 1));
		return Out;
	}

	FVector2f SampleLiftRange(const FPackage& Package)
	{
		return FVector2f(float(Constant(Package, TEXT("lift_range.0"), -29.645139)), float(Constant(Package, TEXT("lift_range.1"), 3.494595)));
	}

	FPicks AddSample(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Heat, FRDGBufferRef Columns0,
		FRDGBufferRef EdgeMask, const FIntVector& Lo, const FSampleSettings& Settings, FRDGBufferRef CoverageColumns)
	{
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.Sample");
		const uint32 Elements = uint32(Classes)*FTileTerrain::CropX*FTileTerrain::CropY*FTileTerrain::CropZ;
		const uint32 SumGroups = FMath::DivideAndRoundUp(Elements, 256u);
		FPicks Out;
		Out.Picks = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, MaxPicks), TEXT("PD.Picks"));
		Out.LogProb = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, MaxPicks), TEXT("PD.PickLogProb"));
		Out.Count = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, 1), TEXT("PD.PickCount"));
		FRDGBufferRef Keys = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, Elements), TEXT("PD.SampleKeys"));
		FRDGBufferRef Stats = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, 2), TEXT("PD.SampleStats"));
		FRDGBufferRef Partial = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, SumGroups), TEXT("PD.SamplePartial"));
		AddClearUAVPass(Graph, Graph.CreateUAV(Stats), 0u);

		FSampleParameters P;
		P.Crop = FIntVector(FTileTerrain::CropX, FTileTerrain::CropY, FTileTerrain::CropZ);
		P.Lo = Lo;
		P.Origin = Terrain.Origin;
		P.Voxel = FTileTerrain::Voxel;
		P.GridSize = FIntPoint(Terrain.Shape.X, Terrain.Shape.Y);
		P.Margin = FTileTerrain::Margin;
		P.Region = FVector4f(-Terrain.Core*.5f, -Terrain.Core*.5f, Terrain.Core*.5f, Terrain.Core*.5f);
		P.LiftRange = SampleLiftRange(Package);
		P.InverseTemperature = 1.f/FMath::Max(Settings.Temperature, 1e-6f);
		P.Seed = Settings.Seed;
		P.MaxPicks = FMath::Min<uint32>(Settings.MaxPicks, MaxPicks);
		P.Extent = float(Terrain.Extent);
		P.Resolution = Terrain.Extent+1;
		P.Heat = Graph.CreateSRV(Heat, PF_R32_FLOAT);
		P.Columns0 = Graph.CreateSRV(Columns0);
		P.EdgeMask = Graph.CreateSRV(EdgeMask);
		P.UseCoverageColumns = CoverageColumns != nullptr;
		P.CoverageColumns = Graph.CreateSRV(CoverageColumns ? CoverageColumns : EdgeMask);
		P.Keys = Graph.CreateUAV(Keys);
		P.Stats = Graph.CreateUAV(Stats);
		P.PartialSums = Graph.CreateUAV(Partial);
		AddPass<FPDKeysCS>(Graph, TEXT("SampleKeys"), P, FIntVector(SumGroups, 1, 1));
		AddPass<FPDSumCS>(Graph, TEXT("SampleSum"), P, FIntVector(SumGroups, 1, 1));
		// Top-k rounds: sort 1024 entries per group, keep 64, until one group remains.
		uint32 Count = Elements;
		FRDGBufferRef In = nullptr;
		bool bFirst = true;
		while (bFirst || Count > 64)
		{
			const uint32 Groups = FMath::DivideAndRoundUp(Count, 1024u);
			FRDGBufferRef Next = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(8, Groups*64), TEXT("PD.SampleTop"));
			FSampleParameters R = P;
			R.InputCount = bFirst ? 0xffffffffu : Count;
			// Round 0 reads the keys; TopIn still has to be bound.
			R.TopIn = Graph.CreateSRV(In ? In : CreateStructuredBuffer(Graph, TEXT("PD.SampleTopNone"), TArray<FVector2f>{FVector2f(0, 0)}));
			R.TopOut = Graph.CreateUAV(Next);
			AddPass<FPDTopKCS>(Graph, TEXT("SampleTopK"), R, FIntVector(Groups, 1, 1));
			In = Next;
			Count = Groups*64;
			bFirst = false;
		}
		FSampleParameters F = P;
		F.InputCount = SumGroups;
		F.TopIn = Graph.CreateSRV(In);
		F.Keys = nullptr;
		F.Picks = Graph.CreateUAV(Out.Picks);
		F.PickLogProb = Graph.CreateUAV(Out.LogProb);
		F.PickCount = Graph.CreateUAV(Out.Count);
		AddPass<FPDFinalizeCS>(Graph, TEXT("SampleFinalize"), F, FIntVector(1, 1, 1));
		return Out;
	}

	void AddPoseHead(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Field, FRDGBufferRef Input,
		FRDGBufferRef Features, uint32 FeatureBytes, const FIntVector& Lo, const FPicks& Picks, FRDGBufferRef Candidates, FRDGBufferRef CandidateInfo)
	{
		FHeadParameters P = HeadParameters(Graph, Package, Terrain, Field, Lo);
		P.Count = MaxPicks;
		P.Input = Graph.CreateSRV(Input, PF_R32_FLOAT);
		P.Features = Graph.CreateSRV(Features, FeatureBytes == 2 ? PF_R16F : PF_R32_FLOAT);
		P.Picks = Graph.CreateSRV(Picks.Picks);
		P.PickLogProb = Graph.CreateSRV(Picks.LogProb);
		P.PickCount = Graph.CreateSRV(Picks.Count);
		P.PoseW0 = Raw(Graph, Package, TEXT("policy/pose.0.weight"));
		P.PoseB0 = Raw(Graph, Package, TEXT("policy/pose.0.bias"));
		P.PoseW1 = Raw(Graph, Package, TEXT("policy/pose.3.weight"));
		P.PoseB1 = Raw(Graph, Package, TEXT("policy/pose.3.bias"));
		P.PoseW2 = Raw(Graph, Package, TEXT("policy/pose.6.weight"));
		P.PoseB2 = Raw(Graph, Package, TEXT("policy/pose.6.bias"));
		P.ClassEmbedding = Raw(Graph, Package, TEXT("policy/class_embedding.weight"));
		P.ContactW0 = Raw(Graph, Package, TEXT("policy/contact_head.net.0.weight"));
		P.ContactB0 = Raw(Graph, Package, TEXT("policy/contact_head.net.0.bias"));
		P.ContactW1 = Raw(Graph, Package, TEXT("policy/contact_head.net.2.weight"));
		P.ContactB1 = Raw(Graph, Package, TEXT("policy/contact_head.net.2.bias"));
		P.Candidates = Graph.CreateUAV(Candidates);
		P.CandidateInfo = Graph.CreateUAV(CandidateInfo);
		AddPass<FPDPoseHeadCS>(Graph, TEXT("PoseHead"), P, FIntVector(MaxPicks, 1, 1));
	}

	void AddCritic(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, FRDGBufferRef Field, FRDGBufferRef Canvas,
		const FIntVector& CanvasLo, FRDGBufferRef Poses, uint32 Capacity, FRDGBufferRef CountBuffer, bool bSet, FRDGBufferRef Out)
	{
		if (Capacity == 0) return;
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.Critic");
		FHeadParameters P = HeadParameters(Graph, Package, Terrain, Field, CanvasLo);
		P.Count = Capacity;
		P.UseCountBuffer = CountBuffer ? 1 : 0;
		P.CriticSet = bSet ? 1 : 0;
		P.CriticCount = Graph.CreateSRV(CountBuffer ? CountBuffer : CreateStructuredBuffer(Graph, TEXT("PD.CriticCountNone"), TArray<uint32>{Capacity}));
		P.CriticPoses = Graph.CreateSRV(Poses);
		if (bSet) P.Input = Graph.CreateSRV(Canvas, PF_R32_FLOAT);
		P.PlanePoints = Raw(Graph, Package, TEXT("critic_geo/plane_points"), 4);
		P.PlaneNormals = Raw(Graph, Package, TEXT("critic_geo/plane_normals"), 3);
		P.PlaneQ = Raw(Graph, Package, TEXT("critic_geo/plane_q"), 3);
		P.PlaneContacts = Raw(Graph, Package, TEXT("critic_geo/plane_contacts"), 3);
		P.BodyPoints = Raw(Graph, Package, TEXT("critic_geo/body_points"), 3);
		P.BodyQ = Raw(Graph, Package, TEXT("critic_geo/body_q"), 3);
		P.PointW0 = Raw(Graph, Package, TEXT("critic/point.0.weight"));
		P.PointB0 = Raw(Graph, Package, TEXT("critic/point.0.bias"));
		P.PointW1 = Raw(Graph, Package, TEXT("critic/point.2.weight"));
		P.PointB1 = Raw(Graph, Package, TEXT("critic/point.2.bias"));
		P.PointW2 = Raw(Graph, Package, TEXT("critic/point.4.weight"));
		P.PointB2 = Raw(Graph, Package, TEXT("critic/point.4.bias"));
		P.BodyW0 = Raw(Graph, Package, TEXT("critic/body.0.weight"));
		P.BodyB0 = Raw(Graph, Package, TEXT("critic/body.0.bias"));
		P.BodyW1 = Raw(Graph, Package, TEXT("critic/body.2.weight"));
		P.BodyB1 = Raw(Graph, Package, TEXT("critic/body.2.bias"));
		P.BodyW2 = Raw(Graph, Package, TEXT("critic/body.4.weight"));
		P.BodyB2 = Raw(Graph, Package, TEXT("critic/body.4.bias"));
		P.CriticEmbedding = Raw(Graph, Package, TEXT("critic/embedding.weight"));
		P.HeadW0 = Raw(Graph, Package, TEXT("critic/head.0.weight"));
		P.HeadB0 = Raw(Graph, Package, TEXT("critic/head.0.bias"));
		P.HeadW1 = Raw(Graph, Package, TEXT("critic/head.2.weight"));
		P.HeadB1 = Raw(Graph, Package, TEXT("critic/head.2.bias"));
		P.HeadW2 = Raw(Graph, Package, TEXT("critic/head.4.weight"));
		P.HeadB2 = Raw(Graph, Package, TEXT("critic/head.4.bias"));
		P.SetW0 = Raw(Graph, Package, TEXT("critic/set_head.0.weight"));
		P.SetB0 = Raw(Graph, Package, TEXT("critic/set_head.0.bias"));
		P.SetW1 = Raw(Graph, Package, TEXT("critic/set_head.2.weight"));
		P.SetB1 = Raw(Graph, Package, TEXT("critic/set_head.2.bias"));
		P.SetW2 = Raw(Graph, Package, TEXT("critic/set_head.4.weight"));
		P.SetB2 = Raw(Graph, Package, TEXT("critic/set_head.4.bias"));
		FRDGBufferRef PlanePartial = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, Capacity*(PlanePoints/Chunk)*256), TEXT("PD.CriticPlanePartial"));
		FRDGBufferRef BodyPartial = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, bSet ? Capacity*(BodyPoints/Chunk)*256 : 1), TEXT("PD.CriticBodyPartial"));
		P.PlanePartial = Graph.CreateUAV(PlanePartial);
		P.BodyPartial = Graph.CreateUAV(BodyPartial);
		P.CriticOut = Graph.CreateUAV(Out);
		AddPass<FPDCriticPlaneCS>(Graph, TEXT("CriticPlane"), P, FIntVector(PlanePoints/Chunk, int32(Capacity), 1));
		if (bSet) AddPass<FPDCriticBodyCS>(Graph, TEXT("CriticBody"), P, FIntVector(BodyPoints/Chunk, int32(Capacity), 1));
		AddPass<FPDCriticHeadCS>(Graph, TEXT("CriticHead"), P, FIntVector(int32(Capacity), 1, 1));
	}

	void AddRank(FRDGBuilder& Graph, const FPackage& Package, const FTileTerrain& Terrain, const FPicks& Picks, FRDGBufferRef CandidateInfo,
		FRDGBufferRef CriticOut, FRDGBufferRef Order)
	{
		FRDGBufferRef Field = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, 1), TEXT("PD.RankNoField"));
		AddClearUAVPass(Graph, Graph.CreateUAV(Field), 0u);
		FHeadParameters P = HeadParameters(Graph, Package, Terrain, Field, FIntVector::ZeroValue);
		P.Count = MaxPicks;
		P.PickCount = Graph.CreateSRV(Picks.Count);
		P.CandidateInfo = Graph.CreateUAV(CandidateInfo);
		P.CriticOut = Graph.CreateUAV(CriticOut);
		P.Order = Graph.CreateUAV(Order);
		AddPass<FPDRankCS>(Graph, TEXT("Rank"), P, FIntVector(1, 1, 1));
	}
}
