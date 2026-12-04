#include "PlaneDeformModel/PDTerrain.h"

namespace PlaneDeformModel
{
	namespace
	{
		constexpr double CurvatureScale = 40.0;                     // ds_dataset.CURVATURE_SCALE
		constexpr double HeightPadBelow = 64.0, HeightPadAbove = 128.0;   // ds_inference_terrain.bind

		/** 1-D correlation along one axis of an N x N grid with clamped ('nearest') or mirrored ('reflect') borders. */
		void Correlate(const TArray<double>& In, TArray<double>& Out, int32 N, int32 Axis, TConstArrayView<double> Kernel, bool bReflect, const FIntRect& Area)
		{
			const int32 R = Kernel.Num()/2;
			Out.SetNumUninitialized(N*N);
			for (int32 A = Area.Min.X; A < Area.Max.X; ++A)
				for (int32 B = Area.Min.Y; B < Area.Max.Y; ++B)
				{
					double Sum = 0;
					for (int32 K = -R; K <= R; ++K)
					{
						int32 I = (Axis == 0 ? A : B)+K;
						if (bReflect) I = I < 0 ? -I-1 : I >= N ? 2*N-I-1 : I;
						I = FMath::Clamp(I, 0, N-1);
						Sum += Kernel[K+R]*(Axis == 0 ? In[I*N+B] : In[A*N+I]);
					}
					Out[A*N+B] = Sum;
				}
		}

		/** scipy.ndimage.uniform_filter(h, size, mode='nearest'). */
		FIntRect Expanded(FIntRect Area,int32 X,int32 Y,int32 N)
		{
			const FIntPoint Halo(X,Y);
			return FIntRect((Area.Min-Halo).ComponentMax(FIntPoint::ZeroValue),(Area.Max+Halo).ComponentMin(FIntPoint(N,N)));
		}

		TArray<double> Box(const TArray<double>& H, int32 N, int32 Size,const FIntRect& Area)
		{
			TArray<double> Kernel, Tmp, Out;
			Kernel.Init(1.0/Size, Size);
			Correlate(H, Tmp, N, 0, Kernel, false,Expanded(Area,0,Size/2,N));
			Correlate(Tmp, Out, N, 1, Kernel, false,Area);
			return Out;
		}
	}

	float FTileTerrain::Vertex(int32 U, int32 V) const
	{
		const int32 N = Extent+1;
		return Field[FMath::Clamp(V, 0, N-1)*N+FMath::Clamp(U, 0, N-1)];
	}

	float FTileTerrain::CellHeight(double X, double Y) const
	{
		const double GX = X+Extent*.5-.5, GY = Y+Extent*.5-.5;
		const int32 IX = FMath::Clamp(FMath::FloorToInt32(GX), 0, Extent-2), IY = FMath::Clamp(FMath::FloorToInt32(GY), 0, Extent-2);
		const double FX = FMath::Clamp(GX-IX, 0.0, 1.0), FY = FMath::Clamp(GY-IY, 0.0, 1.0);
		const float* C = Cells.GetData();
		const double A = C[IX*Extent+IY]*(1-FX)+C[(IX+1)*Extent+IY]*FX;
		const double B = C[IX*Extent+IY+1]*(1-FX)+C[(IX+1)*Extent+IY+1]*FX;
		return float(A*(1-FY)+B*FY);
	}

	void FTileTerrain::Surface(double X, double Y, double& Height, FVector3d& Normal) const
	{
		const double U = X+Extent*.5, V = Extent*.5-Y;
		const int32 CX = FMath::Clamp(FMath::FloorToInt32(U), 0, Extent-1), CZ = FMath::Clamp(FMath::FloorToInt32(V), 0, Extent-1);
		const double FU = U-CX, FV = V-CZ;
		const double A = Vertex(CX, CZ), B = Vertex(CX+1, CZ), C = Vertex(CX, CZ+1), D = Vertex(CX+1, CZ+1);
		const bool bFirst = FU+FV <= 1;
		Height = bFirst ? A+(B-A)*FU+(C-A)*FV : D+(C-D)*(1-FU)+(B-D)*(1-FV);
		const double Dx = bFirst ? B-A : D-C, Dz = bFirst ? C-A : D-B;
		Normal = FVector3d(-Dx, Dz, 1).GetSafeNormal();
	}

	FVector3d FTileTerrain::StableContact(const FVector3d& P) const
	{
		const double U = P.X+Extent*.5, V = Extent*.5-P.Y;
		const double CX = FMath::Clamp(FMath::FloorToDouble(U), 0., double(Extent-1)), CZ = FMath::Clamp(FMath::FloorToDouble(V), 0., double(Extent-1));
		const double FU = U-CX, FV = V-CZ;
		const bool bFirst = FU+FV <= 1;
		FVector3d W = bFirst ? FVector3d(1-FU-FV, FU, FV) : FVector3d(1-FU, 1-FV, FU+FV-1);
		W = FVector3d(FMath::Max(W.X, .002), FMath::Max(W.Y, .002), FMath::Max(W.Z, .002));
		W /= W.X+W.Y+W.Z;
		const double SU = bFirst ? W.Y : 1-W.X, SV = bFirst ? W.Z : 1-W.Y;
		return FVector3d(float(CX+SU-Extent*.5), float(Extent*.5-(CZ+SV)), float(P.Z));
	}

	bool FTileTerrain::OnField(double X, double Y) const
	{
		const double U = X+Extent*.5, V = Extent*.5-Y;
		return FMath::IsFinite(U) && FMath::IsFinite(V) && U >= 0 && V >= 0 && U <= Extent && V <= Extent;
	}

	FMatrix44d SlopeFrame(const FVector3d& Normal)
	{
		const FVector3d N = Normal.GetSafeNormal();
		FVector3d T = FVector3d::CrossProduct(FVector3d(0, 0, 1), N);
		T = T.Length() < 1e-12 ? FVector3d(-1, 0, 0) : T.GetSafeNormal();
		const FVector3d U = FVector3d::CrossProduct(N, T);
		FMatrix44d M = FMatrix44d::Identity;
		for (int32 R = 0; R < 3; ++R)
		{
			M.M[R][0] = T[R];
			M.M[R][1] = U[R];
			M.M[R][2] = N[R];
		}
		return M;
	}

	bool FTileTerrain::Build(TArray<float> InField, int32 InExtent, int32 InCore, FString& Error, const FTileTerrain* Previous, FIntRect DirtyVertices,TFunctionRef<bool()> Continue)
	{
		const int32 E = InExtent, N = E+1;
		if (E <= 0 || E%4 || InField.Num() != N*N || InCore <= 0 || InCore > E || InCore%2)
		{
			Error = FString::Printf(TEXT("Terrain needs an (E+1)^2 field with E a multiple of 4 and an even core (got %d values, E %d, core %d)"), InField.Num(), E, InCore);
			return false;
		}
		Extent = E;
		Core = InCore;
		Field = MoveTemp(InField);

		// 1 m cell-centre heights [x][y]: vertex (x, y) is field row E - y, column x (prepare_planedeform_dataset.cell_heightmap).
		auto V = [this, N, E](int32 X, int32 Y) { return double(Field[(E-Y)*N+X]); };
		FIntRect CellsToBuild(0,0,E,E);
		if (Previous)
		{
			Cells=Previous->Cells;
			CellsToBuild=FIntRect(DirtyVertices.Min.X-1,E-DirtyVertices.Max.Y,DirtyVertices.Max.X,E-DirtyVertices.Min.Y+1);
			CellsToBuild.Clip(FIntRect(0,0,E,E));
		}
		else Cells.SetNumUninitialized(E*E);
		for (int32 X = CellsToBuild.Min.X; X < CellsToBuild.Max.X; ++X)
			for (int32 Y = CellsToBuild.Min.Y; Y < CellsToBuild.Max.Y; ++Y) Cells[X*E+Y] = float((V(X, Y)+V(X+1, Y)+V(X, Y+1)+V(X+1, Y+1))*.25);

		// 2 m grid: means of 2 x 2 cells (ds_inference_terrain.bind), then ds_dataset.terrain_features.
		const int32 G = E/2;
		TArray<double> H;
		H.SetNumUninitialized(G*G);
		MinHeight = TNumericLimits<float>::Max();
		MaxHeight = TNumericLimits<float>::Lowest();
		for (int32 I = 0; I < G; ++I)
			for (int32 J = 0; J < G; ++J)
			{
				const float* C = Cells.GetData();
				const float Mean = (C[(2*I)*E+2*J]+C[(2*I+1)*E+2*J]+C[(2*I)*E+2*J+1]+C[(2*I+1)*E+2*J+1])*.25f;
				H[I*G+J] = Mean;
				MinHeight = FMath::Min(MinHeight, Mean);
				MaxHeight = FMath::Max(MaxHeight, Mean);
			}
		auto Gradient = [&H, G](int32 I, int32 J, int32 Axis)
		{
			auto At = [&H, G](int32 A, int32 B) { return H[A*G+B]; };
			const int32 K = Axis == 0 ? I : J;
			auto Step = [&](int32 D) { return Axis == 0 ? At(I+D, J) : At(I, J+D); };
			if (K == 0) return (Step(1)-Step(0))/Voxel;
			if (K == G-1) return (Step(0)-Step(-1))/Voxel;
			return (Step(1)-Step(-1))/(2*Voxel);
		};
		// Largest feature footprint is the 65-wide box on the 2 m grid. All separable
		// passes use the same kernels and border modes as a full build.
		const FIntRect Features=Expanded(FIntRect(CellsToBuild.Min/2,(CellsToBuild.Max+FIntPoint(1,1))/2),32,32,G);
		if (!Continue()) return false;
		const TArray<double> Box32=Box(H,G,17,Features);
		if (!Continue()) return false;
		const TArray<double> Box128=Box(H,G,65,Features);
		if (!Continue()) return false;
		// Curvature: Laplacian (mode 'reflect') of the Gaussian-smoothed surface (sigma 8 m = 4 cells, truncate 4, mode 'nearest').
		TArray<double> Gauss;
		const int32 Radius = 16;
		double Sum = 0;
		for (int32 K = -Radius; K <= Radius; ++K) Sum += Gauss.Add_GetRef(FMath::Exp(-.5*K*K/16.0));
		for (double& W : Gauss) W /= Sum;
		TArray<double> Tmp, Smooth, LapX, LapY;
		const FIntRect SmoothArea=Expanded(Features,1,1,G);
		Correlate(H, Tmp, G, 0, Gauss, false,Expanded(SmoothArea,0,Radius,G));
		Correlate(Tmp, Smooth, G, 1, Gauss, false,SmoothArea);
		const double Lap[] = {1, -2, 1};
		Correlate(Smooth, LapX, G, 0, Lap, true,Features);
		Correlate(Smooth, LapY, G, 1, Lap, true,Features);

		if (!Continue()) return false;

		// Pad (edge mode) to whole prediction cores plus the margin on both sides.
		const int32 CoreVoxels = CropX-2*Margin;
		const int32 Interior = FMath::DivideAndRoundUp(G, CoreVoxels)*CoreVoxels;
		const int32 Padded = Interior+2*Margin;
		const double Z0 = FMath::FloorToDouble((MinHeight-HeightPadBelow)/Voxel)*Voxel;
		const int32 NZ = FMath::Max(CropZ, FMath::CeilToInt32((MaxHeight+HeightPadAbove-Z0)/Voxel));
		Origin = FVector3f(float(-E*.5-Margin*Voxel), float(-E*.5-Margin*Voxel), float(Z0));
		Shape = FIntVector(Padded, Padded, NZ);
		if (Previous) { Columns0=Previous->Columns0; Columns1=Previous->Columns1; }
		else { Columns0.SetNumUninitialized(Padded*Padded); Columns1.SetNumUninitialized(Padded*Padded); }
		const FIntRect Output(Features.Min.X==0?0:Features.Min.X+Margin,Features.Min.Y==0?0:Features.Min.Y+Margin,
			Features.Max.X==G?Padded:Features.Max.X+Margin,Features.Max.Y==G?Padded:Features.Max.Y+Margin);
		for (int32 PX = Output.Min.X; PX < Output.Max.X; ++PX)
			for (int32 PY = Output.Min.Y; PY < Output.Max.Y; ++PY)
			{
				const int32 I = FMath::Clamp(PX-Margin, 0, G-1), J = FMath::Clamp(PY-Margin, 0, G-1), K = I*G+J;
				const FVector3d Normal = FVector3d(-Gradient(I, J, 0), -Gradient(I, J, 1), 1).GetSafeNormal();
				const double Slope = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(Normal.Z, -1.0, 1.0)))/90.0;
				const double Rel32 = FMath::Clamp((H[K]-Box32[K])/16.0, -1.0, 1.0), Rel128 = FMath::Clamp((H[K]-Box128[K])/32.0, -1.0, 1.0);
				const double Curvature = FMath::Clamp((LapX[K]+LapY[K])/(Voxel*Voxel)*CurvatureScale, -1.0, 1.0);
				Columns0[PX*Padded+PY] = FVector4f(float(H[K]), float(Normal.X), float(Normal.Y), float(Normal.Z));
				Columns1[PX*Padded+PY] = FVector4f(float(Slope), float(Rel32), float(Rel128), float(Curvature));
			}

		// Windows (ds_model.windows_for over the core region; np.unique sorts them).
		const int32 Lo = FMath::FloorToInt32((-Core*.5-Origin.X)/Voxel), Hi = FMath::CeilToInt32((Core*.5-Origin.X)/Voxel);
		TSet<FIntVector> Seen;
		Windows.Reset();
		for (int32 X = Lo-Margin; X < Hi-Margin; X += CoreVoxels)
			for (int32 Y = Lo-Margin; Y < Hi-Margin; Y += CoreVoxels)
			{
				float WMin = TNumericLimits<float>::Max(), WMax = TNumericLimits<float>::Lowest();
				for (int32 A = FMath::Max(X, 0); A < FMath::Min(X+CropX, Padded); ++A)
					for (int32 B = FMath::Max(Y, 0); B < FMath::Min(Y+CropY, Padded); ++B)
					{
						WMin = FMath::Min(WMin, Columns0[A*Padded+B].X);
						WMax = FMath::Max(WMax, Columns0[A*Padded+B].X);
					}
				int32 Z = int32((WMin-Origin.Z)/Voxel)-CropZ/4;                  // Python int(): truncation
				const int32 ZHi = int32((WMax-Origin.Z)/Voxel)+CropZ/2;
				while (true)
				{
					const FIntVector Window(FMath::Clamp(X, 0, Padded-CropX), FMath::Clamp(Y, 0, Padded-CropY), FMath::Clamp(Z, 0, NZ-CropZ));
					if (!Seen.Contains(Window)) Windows.Add(Window);
					Seen.Add(Window);
					if (Z+CropZ >= ZHi) break;
					Z += CropZ;
				}
			}
		Windows.Sort([](const FIntVector& A, const FIntVector& B) { return A.X != B.X ? A.X < B.X : A.Y != B.Y ? A.Y < B.Y : A.Z < B.Z; });
		return true;
	}
}
