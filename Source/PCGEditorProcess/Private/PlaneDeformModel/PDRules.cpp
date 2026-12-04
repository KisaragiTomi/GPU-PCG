#include "PlaneDeformModel/PDRules.h"

#include "GlobalShader.h"
#include "PlaneDeformModel/PDModelPackage.h"
#include "PlaneDeformModel/PDTerrain.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "ShaderParameterStruct.h"

namespace PlaneDeformModel
{
	BEGIN_SHADER_PARAMETER_STRUCT(FRuleParameters, )
		SHADER_PARAMETER(uint32, Count)
		SHADER_PARAMETER(uint32, First)
		SHADER_PARAMETER(uint32, ChunkSize)
		SHADER_PARAMETER(int32, RasterCapacity)
		SHADER_PARAMETER(float, Extent)
		SHADER_PARAMETER(int32, Resolution)
		SHADER_PARAMETER(float, NormalLimit)
		SHADER_PARAMETER(float, TwistLimit)
		SHADER_PARAMETER(float, DeformationLimit)
		SHADER_PARAMETER(float, HorizontalLimit)
		SHADER_PARAMETER(float, ProbeSpacing)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint2>, ProbeStats)
		SHADER_PARAMETER(int32, CheckOrientation)
		SHADER_PARAMETER(FVector4f, Window)
		SHADER_PARAMETER(int32, CheckRedundancy)
		SHADER_PARAMETER(uint32, PlacedLimit)
		SHADER_PARAMETER(int32, RoofAdd)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<PDRow>, Poses)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<PDGate>, Gates)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int4>, Rects)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, HeightKeys)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TriangleKeys)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, Field)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, BvhBox)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int4>, BvhLink)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, BvhTri)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, NodePtr)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, TriPtr)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ColLo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, ColHi)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Contacts)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float>, Frames)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PlanePoints)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int4>, PlaneTris)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, PlanePointPtr)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, PlaneTriPtr)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PlaneLo)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, PlaneHi)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Samples)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, SamplePtr)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<int>, Steep)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Targets)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Directions)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<float4>, Validation)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, TargetCount)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, ValidationCount)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<float4>, Placed)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, PlacedCount)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, SceneSums)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, Roof)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, RoofOffsets)
		SHADER_PARAMETER(uint32, CoverCapacity)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint>, CoverSlots)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<int>, CoverStatus)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, CoverOffsets)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, CoverCounts)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, CoverPool)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, CoverCursor)
	END_SHADER_PARAMETER_STRUCT()

#define PD_RULE_SHADER(Name, Entry) \
	class Name : public FGlobalShader \
	{ \
		DECLARE_GLOBAL_SHADER(Name); \
		SHADER_USE_PARAMETER_STRUCT(Name, FGlobalShader); \
		using FParameters = FRuleParameters; \
		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& P) { return IsFeatureLevelSupported(P.Platform, ERHIFeatureLevel::SM6); } \
	}; \
	IMPLEMENT_GLOBAL_SHADER(Name, "/Plugin/PCGPlugins/Shaders/Private/PlaneDeformModel/PDRules.usf", Entry, SF_Compute);

	PD_RULE_SHADER(FPDPoseGateCS, "PoseGateCS")
	PD_RULE_SHADER(FPDDeformClearCS, "DeformClearCS")
	PD_RULE_SHADER(FPDDeformHeightCS, "DeformHeightCS")
	PD_RULE_SHADER(FPDDeformTriangleCS, "DeformTriangleCS")
	PD_RULE_SHADER(FPDDeformMeanCS, "DeformMeanCS")
	PD_RULE_SHADER(FPDProbeCS, "ProbeCS")
	PD_RULE_SHADER(FPDCoveredPointProbeCS, "CoveredPointProbeCS")
	PD_RULE_SHADER(FPDSceneClearCS, "SceneClearCS")
	PD_RULE_SHADER(FPDSceneCoverCS, "SceneCoverCS")
	PD_RULE_SHADER(FPDSceneOverlapCS, "SceneOverlapCS")
	PD_RULE_SHADER(FPDSceneFinalizeCS, "SceneFinalizeCS")
	PD_RULE_SHADER(FPDSceneAddCS, "SceneAddCS")
	PD_RULE_SHADER(FPDRoofRasterCS, "RoofRasterCS")
	PD_RULE_SHADER(FPDRoofCoverCS, "RoofCoverCS")
#undef PD_RULE_SHADER

	namespace
	{
		constexpr float Steepness = 0.50000100f;                // cos 60 deg + 1e-6 (ds_rule_scores.STEEP)
		constexpr float ValidationWeights[4][3] = {{.6f, .2f, .2f}, {.2f, .6f, .2f}, {.2f, .2f, .6f}, {.45f, .45f, .1f}};
		constexpr float AngleLimit = 7.5f+.001f;               // ds_rule_labels NORMAL_LIMIT / TWIST_LIMIT + tolerance
		constexpr float Tolerance = 1e-4f;                      // deformation and horizontal-distance tolerances
		constexpr uint32 ChunkSize = 128;

		template<typename TShader>
		void AddPass(FRDGBuilder& Graph, const TCHAR* Name, const FRuleParameters& Base, FIntVector Groups)
		{
			if (Groups.X <= 0 || Groups.Y <= 0 || Groups.Z <= 0) return;
			TShaderMapRef<TShader> Shader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
			FRuleParameters* P = Graph.AllocParameters<FRuleParameters>();
			*P = Base;
			FComputeShaderUtils::AddPass(Graph, RDG_EVENT_NAME("PlaneDeformModel.%s", Name), ERDGPassFlags::Compute, Shader, P, Groups);
		}

		int32 RasterCapacity(const FPackage& Package)
		{
			const int32 Side = FMath::CeilToInt32(Package.MaxPlaneDiagonal())+2;
			return Side*Side;
		}

		float MaxCollisionDiagonal(const FPackage& Package)
		{
			const FArray* Lo = Package.Find(TEXT("rules/col_lo"));
			const FArray* Hi = Package.Find(TEXT("rules/col_hi"));
			float Diagonal = 0;
			if (Lo && Hi)
			{
				const TConstArrayView64<float> L = Lo->View<float>(), H = Hi->View<float>();
				for (int64 I = 0; I+2 < L.Num(); I += 3) Diagonal = FMath::Max(Diagonal, float(FVector3d(H[I]-L[I], H[I+1]-L[I+1], H[I+2]-L[I+2]).Length()));
			}
			return Diagonal;
		}

		/** Thread groups of 256 covering the steep cells (2 per 1 m cell) under any pose of the largest collision box. */
		int32 CoverGroups(const FPackage& Package)
		{
			const int32 Side = FMath::CeilToInt32(MaxCollisionDiagonal(Package))+2;
			return FMath::DivideAndRoundUp(Side*Side*2, 256);
		}

		/** Roof lattice cells for a pose (PDRules.usf RoofFrame, with a margin for float rounding): the 0.25 m lattice over
		 *  the x / z extent of its rotated collision box. Godot B = C^T R C, so |B| rows x and z are |R| rows 0 and 1
		 *  with the columns in Godot order (0, 2, 1). */
		uint32 RoofCells(const FPackage& Package, const FRow& Row)
		{
			const FArray* Lo = Package.Find(TEXT("rules/col_lo"));
			const FArray* Hi = Package.Find(TEXT("rules/col_hi"));
			const int32 Geo = Row.Info.X;
			if (!Lo || !Hi || Geo < 0 || 3*Geo+2 >= Lo->View<float>().Num()) return 1;
			const TConstArrayView64<float> L = Lo->View<float>(), H = Hi->View<float>();
			const double Half[3] = {.5*(H[3*Geo]-L[3*Geo]), .5*(H[3*Geo+1]-L[3*Geo+1]), .5*(H[3*Geo+2]-L[3*Geo+2])};
			const FVector4f Rows[2] = {Row.R0, Row.R1};
			int32 Side[2];
			for (int32 Axis = 0; Axis < 2; ++Axis)
			{
				const double Extent = FMath::Abs(Rows[Axis].X)*Half[0]+FMath::Abs(Rows[Axis].Z)*Half[1]+FMath::Abs(Rows[Axis].Y)*Half[2];
				if (!FMath::IsFinite(Extent)) return 1;
				Side[Axis] = FMath::CeilToInt32((2*Extent+.02)/.25)+3;
			}
			return uint32(Side[0]*Side[1]);
		}

		int32 MaxCollisionTriangles(const FPackage& Package)
		{
			int32 Best = 0;
			for (const FIntPoint& R : Package.Ranges(TEXT("rules/tri_ptr"))) Best = FMath::Max(Best, R.Y);
			return Best;
		}

		/** Adds the roof lattices of the candidates Rows (slot k: Base.First + k, or candidate First alone with bAdd) to Base. */
		void AddRoofPasses(FRDGBuilder& Graph, const FPackage& Package, FRuleParameters& Base, TConstArrayView<FRow> Rows, bool bAdd)
		{
			TArray<uint32> Offsets = {0};
			for (const FRow& Row : Rows) Offsets.Add(Offsets.Last()+RoofCells(Package, Row));
			Base.RoofAdd = bAdd ? 1 : 0;
			Base.RoofOffsets = Graph.CreateSRV(CreateStructuredBuffer(Graph, TEXT("PD.Rules.RoofOffsets"), Offsets));
			FRDGBufferRef Roof = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, FMath::Max(Offsets.Last(), 1u)), TEXT("PD.Rules.Roof"));
			Base.Roof = Graph.CreateUAV(Roof);
			AddClearUAVPass(Graph, Base.Roof, 0u);
			AddPass<FPDRoofRasterCS>(Graph, TEXT("RoofRaster"), Base, FIntVector(FMath::DivideAndRoundUp(MaxCollisionTriangles(Package), 64), Rows.Num(), 1));
		}

		int32 MaxSamples(const FPackage& Package)
		{
			int32 Best = 0;
			for (const FIntPoint& R : Package.Ranges(TEXT("rules/sample_ptr"))) Best = FMath::Max(Best, R.Y);
			return Best;
		}

		int32 MaxPlaneTriangles(const FPackage& Package)
		{
			int32 Best = 0;
			for (const FIntPoint& R : Package.Ranges(TEXT("rules/plane_tri_ptr"))) Best = FMath::Max(Best, R.Y);
			return Best;
		}

		FRuleParameters Parameters(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, FRDGBufferRef Gates,
			uint32 First, uint32 Count, const FGateSettings& Settings)
		{
			FRuleParameters P;
			P.Count = Count;
			P.First = First;
			P.ChunkSize = ChunkSize;
			P.RasterCapacity = RasterCapacity(Package);
			P.Extent = State.Extent;
			P.Resolution = State.Resolution;
			P.NormalLimit = P.TwistLimit = AngleLimit;
			P.DeformationLimit = Settings.DeformationLimit < 0 ? -1.f : Settings.DeformationLimit+Tolerance;
			P.HorizontalLimit = Settings.HorizontalCap < 0 ? -1.f : Settings.HorizontalCap+Tolerance;
			P.ProbeSpacing = 1.f;
			P.CheckOrientation = Settings.bCheckOrientation ? 1 : 0;
			P.Window = FVector4f(0, 0, State.Extent, 0);                        // ds_rule_critic.context_window spans the whole tile window
			P.CheckRedundancy = Settings.bCheckRedundancy ? 1 : 0;
			P.PlacedLimit = uint32(State.PlacedCapacity);
			P.RoofAdd = 0;
			P.CoverCapacity = 0;
			P.Poses = Graph.CreateSRV(Poses);
			P.Gates = Graph.CreateUAV(Gates);
			auto Array = [&Graph, &Package](const TCHAR* Name, int32 Width = 0) { return Graph.CreateSRV(Package.RegisterArray(Graph, Name, Width)); };
			P.BvhBox = Array(TEXT("rules/bvh_box"));
			P.BvhLink = Array(TEXT("rules/bvh_link"), 4);
			P.BvhTri = Array(TEXT("rules/bvh_tri"));
			P.NodePtr = Array(TEXT("rules/node_ptr"));
			P.TriPtr = Array(TEXT("rules/tri_ptr"));
			P.ColLo = Array(TEXT("rules/col_lo"), 3);
			P.ColHi = Array(TEXT("rules/col_hi"), 3);
			P.Contacts = Array(TEXT("rules/contacts"), 3);
			P.Frames = Array(TEXT("rules/frames"));
			P.PlanePoints = Array(TEXT("rules/plane_points"), 4);
			P.PlaneTris = Array(TEXT("rules/plane_tris"), 3);
			P.PlanePointPtr = Array(TEXT("rules/plane_point_ptr"));
			P.PlaneTriPtr = Array(TEXT("rules/plane_tri_ptr"));
			P.PlaneLo = Array(TEXT("rules/plane_lo"), 3);
			P.PlaneHi = Array(TEXT("rules/plane_hi"), 3);
			P.Samples = Array(TEXT("rules/samples"), 3);
			P.SamplePtr = Array(TEXT("rules/sample_ptr"));
			P.Field = Graph.CreateSRV(Graph.RegisterExternalBuffer(State.Field));
			P.Steep = Graph.CreateSRV(Graph.RegisterExternalBuffer(State.Steep));
			P.Targets = Graph.CreateSRV(Graph.RegisterExternalBuffer(State.Targets));
			P.Directions = Graph.CreateSRV(Graph.RegisterExternalBuffer(State.Directions));
			P.Validation = Graph.CreateSRV(Graph.RegisterExternalBuffer(State.Validation));
			P.TargetCount = Graph.CreateUAV(Graph.RegisterExternalBuffer(State.TargetCount));
			P.ValidationCount = Graph.CreateUAV(Graph.RegisterExternalBuffer(State.ValidationCount));
			P.Placed = Graph.CreateUAV(Graph.RegisterExternalBuffer(State.Placed));
			P.PlacedCount = Graph.CreateUAV(Graph.RegisterExternalBuffer(State.PlacedCount));
			return P;
		}
	}

	bool FGate::Redundant() const
	{
		const float Overlap = Samples ? float(Inside)/Samples : 0.f;
		const float Repeat = 1.f-(Hit > 1e-6f ? FMath::Min(FMath::Max(Unique, 0.f), Hit)/Hit : 0.f);
		return Overlap+1e-6f >= .70f && Repeat+1e-6f >= .85f;
	}

	void FTileRules::Build(const FTileTerrain& Terrain,const FTileRules* Previous,FIntRect DirtyVertices,TFunctionRef<bool()> Continue)
	{
		const int32 E = Terrain.Extent;
		Resolution = E+1;
		Extent = float(E);
		Field = Terrain.Field;
		Steep.Init(-1, E*E*2);
		Targets.Reset();
		Directions.Reset();
		Validation.Reset();
		auto F = [this](int32 X, int32 Z) { return Field[Z*Resolution+X]; };
		FIntRect DirtyCells(0,0,E,E);
		if (Previous)
		{
			DirtyCells=FIntRect(DirtyVertices.Min-FIntPoint(1,1),DirtyVertices.Max);
			DirtyCells.Clip(FIntRect(0,0,E,E));
		}
		// Target order is also GPU coverage-bit order. Copy unchanged row segments in
		// original order and rebase their indices as changed triangles add or lose targets.
		auto CopyCells=[&](int32 Begin,int32 End)
		{
			if (Begin==End) return;
			int32 First=INDEX_NONE,Count=0;
			const int32 Base=Targets.Num();
			for (int32 T=Begin*2;T<End*2;++T)
			{
				const int32 Old=Previous->Steep[T];
				if (Old<0) continue;
				if (First==INDEX_NONE) First=Old;
				Steep[T]=Base+Count++;
			}
			if (Count==0) return;
			Targets.Append(Previous->Targets.GetData()+First,Count);
			Directions.Append(Previous->Directions.GetData()+First,Count);
			constexpr int32 Samples=UE_ARRAY_COUNT(ValidationWeights);
			Validation.Append(Previous->Validation.GetData()+First*Samples,Count*Samples);
		};
		for (int32 Z = 0; Z < E; ++Z)
		{
			if (!Continue()) return;
			if (Z<DirtyCells.Min.Y || Z>=DirtyCells.Max.Y) { CopyCells(Z*E,(Z+1)*E); continue; }
			CopyCells(Z*E,Z*E+DirtyCells.Min.X);
			for (int32 X = DirtyCells.Min.X; X < DirtyCells.Max.X; ++X)
			{
				const FVector3f A(X, F(X, Z), Z), B(X+1, F(X+1, Z), Z), C(X, F(X, Z+1), Z+1), D(X+1, F(X+1, Z+1), Z+1);
				const FVector3f Corners[2][3] = {{A, B, C}, {B, D, C}};
				for (int32 Half = 0; Half < 2; ++Half)
				{
					const FVector3f& P = Corners[Half][0];
					const FVector3f& Q = Corners[Half][1];
					const FVector3f& R = Corners[Half][2];
					const FVector3f Cross = FVector3f::CrossProduct(R-P, Q-P);
					const float Length = Cross.Length();
					if (Length*.5f < 1e-5f || Cross.Y/FMath::Max(Length, 1e-12f) > Steepness) continue;
					Steep[(Z*E+X)*2+Half] = Targets.Num();
					Targets.Add(FVector4f((P+Q+R)/3.f, Length*.5f));
					Directions.Add(FVector4f(FVector3f(Cross.X, 0, Cross.Z).GetSafeNormal(), 0));
					for (const auto& W : ValidationWeights) Validation.Add(FVector4f(P*W[0]+Q*W[1]+R*W[2], 0));
				}
			}
			CopyCells(Z*E+DirtyCells.Max.X,(Z+1)*E);
		}
	}

	void FRuleState::Create(FRDGBuilder& Graph, const FTileRules& Rules, int32 InPlacedCapacity)
	{
		Extent = Rules.Extent;
		Resolution = Rules.Resolution;
		PlacedCapacity = InPlacedCapacity;
		auto Upload = [&Graph](TRefCountPtr<FRDGPooledBuffer>& Out, const auto& Data, const TCHAR* Name)
		{
			FRDGBufferRef Buffer = CreateStructuredBuffer(Graph, Name, Data);
			Out = Graph.ConvertToExternalBuffer(Buffer);
		};
		auto Zeros = [&Graph](TRefCountPtr<FRDGPooledBuffer>& Out, uint32 Stride, int32 Count, const TCHAR* Name)
		{
			FRDGBufferRef Buffer = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(Stride, FMath::Max(1, Count)), Name);
			AddClearUAVPass(Graph, Graph.CreateUAV(Buffer), 0u);
			Out = Graph.ConvertToExternalBuffer(Buffer);
		};
		Upload(Field, Rules.Field, TEXT("PD.Rules.Field"));
		Upload(Steep, Rules.Steep, TEXT("PD.Rules.Steep"));
		Upload(Targets, Rules.Targets.Num() ? Rules.Targets : TArray<FVector4f>{FVector4f(0, 0, 0, 0)}, TEXT("PD.Rules.Targets"));
		Upload(Directions, Rules.Directions.Num() ? Rules.Directions : TArray<FVector4f>{FVector4f(0, 0, 0, 0)}, TEXT("PD.Rules.Directions"));
		Upload(Validation, Rules.Validation.Num() ? Rules.Validation : TArray<FVector4f>{FVector4f(0, 0, 0, 0)}, TEXT("PD.Rules.Validation"));
		Zeros(TargetCount, 4, Rules.Targets.Num(), TEXT("PD.Rules.TargetCount"));
		Zeros(ValidationCount, 4, Rules.Validation.Num(), TEXT("PD.Rules.ValidationCount"));
		Zeros(Placed, 16, 5*PlacedCapacity, TEXT("PD.Rules.Placed"));
		Zeros(PlacedCount, 4, 1, TEXT("PD.Rules.PlacedCount"));
	}

	void AddPerRockGates(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 First, uint32 Count,
		FRDGBufferRef Gates, const FGateSettings& Settings)
	{
		if (Count <= First) return;
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.PerRockGates");
		FRuleParameters Base = Parameters(Graph, Package, State, Poses, Gates, First, Count, Settings);
		Base.Rects = Graph.CreateUAV(Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(16, Count), TEXT("PD.Rules.Rects")));
		FRDGBufferRef Heights = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, ChunkSize*Base.RasterCapacity), TEXT("PD.Rules.HeightKeys"));
		FRDGBufferRef Triangles = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, ChunkSize*Base.RasterCapacity), TEXT("PD.Rules.TriangleKeys"));
		Base.HeightKeys = Graph.CreateUAV(Heights);
		Base.TriangleKeys = Graph.CreateUAV(Triangles);
		AddPass<FPDPoseGateCS>(Graph, TEXT("PoseGate"), Base, FIntVector(FMath::DivideAndRoundUp(Count-First, 64u), 1, 1));
		if (Settings.DeformationLimit >= 0)
		{
			const int32 TriangleGroups = FMath::DivideAndRoundUp(MaxPlaneTriangles(Package), 256), RasterGroups = FMath::DivideAndRoundUp(Base.RasterCapacity, 256);
			for (uint32 Chunk = First; Chunk < Count; Chunk += ChunkSize)
			{
				FRuleParameters P = Base;
				P.First = Chunk;
				const int32 InChunk = int32(FMath::Min(ChunkSize, Count-Chunk));
				AddPass<FPDDeformClearCS>(Graph, TEXT("DeformClear"), P, FIntVector(RasterGroups, InChunk, 1));
				AddPass<FPDDeformHeightCS>(Graph, TEXT("DeformHeight"), P, FIntVector(TriangleGroups, InChunk, 1));
				AddPass<FPDDeformTriangleCS>(Graph, TEXT("DeformTriangle"), P, FIntVector(TriangleGroups, InChunk, 1));
				AddPass<FPDDeformMeanCS>(Graph, TEXT("DeformMean"), P, FIntVector(InChunk, 1, 1));
			}
		}
		if (Settings.HorizontalCap >= 0) AddPass<FPDProbeCS>(Graph, TEXT("Probe"), Base, FIntVector(int32(Count-First), 1, 1));
	}

	void AddCoveredPointProbe(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 First, uint32 Count,
		FRDGBufferRef Gates, const FGateSettings& Settings, TConstArrayView<FRow> CpuPoses, float Spacing, FRDGBufferRef ProbeStats)
	{
		if (Count <= First || Settings.HorizontalCap < 0) return;
		check(CpuPoses.Num() >= int32(Count));
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.CoveredPointProbe");
		FRuleParameters Base = Parameters(Graph, Package, State, Poses, Gates, First, Count, Settings);
		Base.ProbeSpacing = FMath::IsFinite(Spacing) ? FMath::Clamp(Spacing, .125f, 4.f) : 1.f;
		if (!ProbeStats) ProbeStats = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(8, Count), TEXT("PD.Rules.ProbeStats"));
		Base.ProbeStats = Graph.CreateUAV(ProbeStats);
		// Bound roof memory independently of the number of candidates (the caller can submit an entire tile).
		for (uint32 Chunk = First; Chunk < Count; Chunk += 32)
		{
			Base.First = Chunk;
			const int32 N = int32(FMath::Min(32u, Count-Chunk));
			AddRoofPasses(Graph, Package, Base, CpuPoses.Slice(Chunk, N), false);
			AddPass<FPDCoveredPointProbeCS>(Graph, TEXT("CoveredPointProbe"), Base, FIntVector(N, 1, 1));
		}
	}

	void AddSceneEvaluate(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 First, uint32 Count,
		FRDGBufferRef Gates, const FGateSettings& Settings, TConstArrayView<FRow> CpuPoses)
	{
		if (Count <= First) return;
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.SceneEvaluate");
		FRuleParameters Base = Parameters(Graph, Package, State, Poses, Gates, First, Count, Settings);
		Base.SceneSums = Graph.CreateUAV(Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(4, 5*Count), TEXT("PD.Rules.SceneSums")));
		const int32 N = int32(Count-First);
		AddPass<FPDSceneClearCS>(Graph, TEXT("SceneClear"), Base, FIntVector(FMath::DivideAndRoundUp(N, 64), 1, 1));
		check(CpuPoses.Num() >= int32(Count));
		AddRoofPasses(Graph, Package, Base, CpuPoses.Slice(First, N), false);
		AddPass<FPDSceneCoverCS>(Graph, TEXT("SceneCover"), Base, FIntVector(CoverGroups(Package), N, 1));
		AddPass<FPDSceneOverlapCS>(Graph, TEXT("SceneOverlap"), Base, FIntVector(FMath::DivideAndRoundUp(MaxSamples(Package), 64), N, 1));
		AddPass<FPDSceneFinalizeCS>(Graph, TEXT("SceneFinalize"), Base, FIntVector(FMath::DivideAndRoundUp(N, 64), 1, 1));
	}

	void AddSceneAdd(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 Index, uint32 Count,
		TConstArrayView<FRow> CpuPoses)
	{
		check(CpuPoses.Num() > int32(Index));
		FRDGBufferRef Dummy = Graph.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FGate), 1), TEXT("PD.Rules.NoGates"));
		FRuleParameters Base = Parameters(Graph, Package, State, Poses, Dummy, Index, Count, FGateSettings());
		AddRoofPasses(Graph, Package, Base, CpuPoses.Slice(Index, 1), true);
		AddPass<FPDSceneAddCS>(Graph, TEXT("SceneAdd"), Base, FIntVector(CoverGroups(Package), 1, 1));
	}

	void AddRoofCover(FRDGBuilder& Graph, const FPackage& Package, FRuleState& State, FRDGBufferRef Poses, uint32 Count,
		FRDGBufferRef Gates, const FRoofCoverOutput& Output)
	{
		if (!Count) return;
		RDG_EVENT_SCOPE(Graph, "PlaneDeformModel.RoofCover");
		FRuleParameters Base = Parameters(Graph, Package, State, Poses, Gates, 0, Count, FGateSettings());
		Base.CoverCapacity = Output.Capacity;
		Base.CoverSlots = Graph.CreateSRV(Output.Slots);
		Base.CoverStatus = Graph.CreateUAV(Output.Status);
		Base.CoverOffsets = Graph.CreateUAV(Output.Offsets);
		Base.CoverCounts = Graph.CreateUAV(Output.Counts);
		Base.CoverPool = Graph.CreateUAV(Output.Pool);
		Base.CoverCursor = Graph.CreateUAV(Output.Cursor);
		// One group per candidate, in dispatches of at most 65535 groups.
		for (uint32 Chunk = 0; Chunk < Count; Chunk += 65535)
		{
			Base.First = Chunk;
			AddPass<FPDRoofCoverCS>(Graph, TEXT("RoofCover"), Base, FIntVector(int32(FMath::Min(65535u, Count-Chunk)), 1, 1));
		}
	}
}
