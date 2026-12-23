// BveDLSS: the engine's third-party temporal upscaler slot (ITemporalUpscaler) filled with NVIDIA DLSS
// super resolution through Streamline (docs/DLSS.md, "利用者が入れる DLSS").
//
// Per frame, two passes replace the engine's TSR:
//   1. "BveDLSS inputs" (our compute shader): the render-size colour, depth and motion copied into
//      textures of our own - motion as DLSS wants it: UV of the previous frame minus UV of this one,
//      from the engine's velocity where an object moved and from the depth and the camera elsewhere.
//      Own textures, used by nothing else, also give exactly known Direct3D states for Streamline.
//   2. "BveDLSS": Streamline's DLSS evaluation on the engine's graphics command list, writing the
//      window-size output.
// When DLSS cannot take a frame (a render size outside every mode), a plain bilinear scale stands in.
#include "BveDLSS.h"
#include "BveDLSSStreamline.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "ID3D12DynamicRHI.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIStaticStates.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "ScreenPass.h"
#include "ShaderCore.h"
#include "ShaderParameterStruct.h"
#include "SystemTextures.h"
#include "TemporalUpscaler.h"

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogBveDLSS, Log, All);

using UE::Renderer::Private::ITemporalUpscaler;

namespace
{
	std::atomic<bool> GEnabled{false};
	FString GStatus = TEXT("not asked for (no -BlDlssDir=)");

	// ---------------- shaders ----------------

	class FBveDLSSInputsCS : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FBveDLSSInputsCS);
		SHADER_USE_PARAMETER_STRUCT(FBveDLSSInputsCS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
			SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneColor)
			SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneDepth)
			SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneVelocity)
			SHADER_PARAMETER(FIntPoint, ColorOffset)
			SHADER_PARAMETER(FIntPoint, DepthOffset)
			SHADER_PARAMETER(FIntPoint, VelocityOffset)
			SHADER_PARAMETER(FIntPoint, VelocityMax)
			SHADER_PARAMETER(FIntPoint, InputSize)
			SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, OutColor)
			SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, OutDepth)
			SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float2>, OutMotion)
		END_SHADER_PARAMETER_STRUCT()

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5) && IsPCPlatform(Parameters.Platform);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FBveDLSSInputsCS, "/Plugin/BveDLSS/Private/BveDLSSInputs.usf", "InputsCS", SF_Compute);

	class FBveDLSSScaleCS : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FBveDLSSScaleCS);
		SHADER_USE_PARAMETER_STRUCT(FBveDLSSScaleCS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneColor)
			SHADER_PARAMETER_SAMPLER(SamplerState, LinearSampler)
			SHADER_PARAMETER(FVector2f, ColorUvMin)
			SHADER_PARAMETER(FVector2f, ColorUvSize)
			SHADER_PARAMETER(FIntPoint, OutputSize)
			SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, OutColor)
		END_SHADER_PARAMETER_STRUCT()

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5) && IsPCPlatform(Parameters.Platform);
		}
	};
	IMPLEMENT_GLOBAL_SHADER(FBveDLSSScaleCS, "/Plugin/BveDLSS/Private/BveDLSSInputs.usf", "ScaleCS", SF_Compute);

	BEGIN_SHADER_PARAMETER_STRUCT(FBveDLSSPassParameters, )
		RDG_TEXTURE_ACCESS(Color, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(Depth, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(Motion, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(Output, ERHIAccess::UAVCompute)
	END_SHADER_PARAMETER_STRUCT()

	// ---------------- helpers ----------------

	void ToFloats(const FMatrix& M, float* Out)
	{
		for (int32 R = 0; R < 4; ++R)
		{
			for (int32 C = 0; C < 4; ++C)
			{
				Out[R * 4 + C] = float(M.M[R][C]);
			}
		}
	}

	// The DLSS mode for this render size: of the modes whose range takes it, the one whose own size is
	// closest. The ranges are asked once per output size (render thread only).
	bool ChooseMode(FIntPoint In, FIntPoint Out, BveStreamline::EMode& OutMode)
	{
		using BveStreamline::EMode;
		struct FRange
		{
			EMode Mode;
			bool bOk;
			FIntPoint Min, Max, Optimal;
		};
		static FIntPoint CachedOut = FIntPoint::ZeroValue;
		static TArray<FRange> Ranges;
		if (Out != CachedOut)
		{
			CachedOut = Out;
			Ranges.Reset();
			for (EMode M : {EMode::DLAA, EMode::MaxQuality, EMode::Balanced, EMode::MaxPerformance, EMode::UltraPerformance})
			{
				FRange R{M, false, FIntPoint::ZeroValue, FIntPoint::ZeroValue, FIntPoint::ZeroValue};
				R.bOk = BveStreamline::GetRange(M, Out, R.Min, R.Max, R.Optimal);
				if (M == EMode::DLAA && R.bOk)
				{
					// DLAA draws at the output size; Streamline may report no range for it
					R.Min.X = FMath::Min(R.Min.X > 0 ? R.Min.X : Out.X, Out.X);
					R.Min.Y = FMath::Min(R.Min.Y > 0 ? R.Min.Y : Out.Y, Out.Y);
					R.Max = FIntPoint(FMath::Max(R.Max.X, Out.X), FMath::Max(R.Max.Y, Out.Y));
				}
				Ranges.Add(R);
				UE_LOG(LogBveDLSS, Log, TEXT("DLSS mode %u for %dx%d: %s render %dx%d (from %dx%d to %dx%d)"), uint32(M), Out.X, Out.Y,
					R.bOk ? TEXT("ok,") : TEXT("not available"), R.Optimal.X, R.Optimal.Y, R.Min.X, R.Min.Y, R.Max.X, R.Max.Y);
			}
		}
		int32 Best = INDEX_NONE;
		int32 BestDist = MAX_int32;
		for (int32 I = 0; I < Ranges.Num(); ++I)
		{
			const FRange& R = Ranges[I];
			if (!R.bOk || In.X < R.Min.X || In.Y < R.Min.Y || In.X > R.Max.X || In.Y > R.Max.Y)
			{
				continue;
			}
			const int32 Dist = FMath::Abs(R.Optimal.X - In.X) + FMath::Abs(R.Optimal.Y - In.Y);
			if (Dist < BestDist)
			{
				Best = I;
				BestDist = Dist;
			}
		}
		if (Best == INDEX_NONE)
		{
			return false;
		}
		OutMode = Ranges[Best].Mode;
		return true;
	}

	// ---------------- the upscaler ----------------

	const TCHAR* const GUpscalerName = TEXT("BveDLSS");

	// What the next frame needs of this one: its camera, for the motion of the camera between the two.
	class FBveDLSSHistory final : public ITemporalUpscaler::IHistory
	{
	public:
		FMatrix ViewProjNoAA = FMatrix::Identity;  // world to clip, without the jitter
		FIntPoint OutputSize = FIntPoint::ZeroValue;
		uint64 GpuBytes = 0;

		virtual const TCHAR* GetDebugName() const override { return GUpscalerName; }
		virtual uint64 GetGPUSizeBytes() const override { return GpuBytes; }

		virtual void AddRef() const override { Refs.fetch_add(1, std::memory_order_relaxed); }
		virtual FReturnedRefCountValue Release() const override
		{
			const uint32 Left = Refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
			if (Left == 0)
			{
				delete this;
			}
			return FReturnedRefCountValue(Left);
		}
		virtual FReturnedRefCountValue GetRefCount() const override { return FReturnedRefCountValue(Refs.load(std::memory_order_relaxed)); }

	private:
		mutable std::atomic<uint32> Refs{0};
	};

	class FBveDLSSUpscaler final : public ITemporalUpscaler
	{
	public:
		virtual const TCHAR* GetDebugName() const override { return GUpscalerName; }
		// DLSS's own modes go from a third (Ultra Performance) to the full size (DLAA)
		virtual float GetMinUpsampleResolutionFraction() const override { return 0.33f; }
		virtual float GetMaxUpsampleResolutionFraction() const override { return 1.f; }
		virtual ITemporalUpscaler* Fork_GameThread(const FSceneViewFamily& ViewFamily) const override { return new FBveDLSSUpscaler(); }

		virtual FOutputs AddPasses(FRDGBuilder& GraphBuilder, const FSceneView& View, const FInputs& Inputs) const override;
	};

	ITemporalUpscaler::FOutputs FBveDLSSUpscaler::AddPasses(FRDGBuilder& GraphBuilder, const FSceneView& View, const FInputs& Inputs) const
	{
		const FIntPoint InSize = Inputs.SceneColor.ViewRect.Size();
		const FIntPoint OutSize = Inputs.OutputViewRect.Size();
		const FBveDLSSHistory* Prev = static_cast<const FBveDLSSHistory*>(Inputs.PrevHistory.GetReference());

		FRDGTextureDesc OutDesc = FRDGTextureDesc::Create2D(OutSize, PF_FloatRGBA, FClearValueBinding::Black, TexCreate_ShaderResource | TexCreate_UAV);
		FRDGTextureRef Output = GraphBuilder.CreateTexture(OutDesc, TEXT("BveDLSS.Output"));

		const FMatrix ViewProjNoAA = View.ViewMatrices.GetWorldToView() * View.ViewMatrices.GetViewToClipNoAA();
		FBveDLSSHistory* NewHistory = new FBveDLSSHistory();
		NewHistory->ViewProjNoAA = ViewProjNoAA;
		NewHistory->OutputSize = OutSize;
		NewHistory->GpuBytes = BveStreamline::EstimatedVramBytes();

		FOutputs Outputs;
		Outputs.FullRes = FScreenPassTexture(Output, Inputs.OutputViewRect);
		Outputs.NewHistory = NewHistory;

		BveStreamline::EMode Mode = BveStreamline::EMode::Off;
		if (!ChooseMode(InSize, OutSize, Mode))
		{
			static int32 Told = 0;
			if (Told++ % 600 == 0)
			{
				UE_LOG(LogBveDLSS, Warning, TEXT("render size %dx%d for %dx%d fits no DLSS mode - scaled plainly this frame"), InSize.X, InSize.Y, OutSize.X, OutSize.Y);
			}
			FBveDLSSScaleCS::FParameters* P = GraphBuilder.AllocParameters<FBveDLSSScaleCS::FParameters>();
			const FIntPoint Extent = Inputs.SceneColor.Texture->Desc.Extent;
			P->SceneColor = Inputs.SceneColor.Texture;
			P->LinearSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
			P->ColorUvMin = FVector2f(float(Inputs.SceneColor.ViewRect.Min.X) / Extent.X, float(Inputs.SceneColor.ViewRect.Min.Y) / Extent.Y);
			P->ColorUvSize = FVector2f(float(InSize.X) / Extent.X, float(InSize.Y) / Extent.Y);
			P->OutputSize = OutSize;
			P->OutColor = GraphBuilder.CreateUAV(Output);
			TShaderMapRef<FBveDLSSScaleCS> Shader(GetGlobalShaderMap(View.GetFeatureLevel()));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("BveDLSS plain scale %dx%d -> %dx%d", InSize.X, InSize.Y, OutSize.X, OutSize.Y), Shader, P,
				FComputeShaderUtils::GetGroupCount(OutSize, FIntPoint(8, 8)));
			return Outputs;
		}

		// 1. the inputs in textures of our own
		FRDGTextureRef Color = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(InSize, PF_FloatRGBA, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV), TEXT("BveDLSS.Color"));
		FRDGTextureRef Depth = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(InSize, PF_R32_FLOAT, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV), TEXT("BveDLSS.Depth"));
		FRDGTextureRef Motion = GraphBuilder.CreateTexture(
			FRDGTextureDesc::Create2D(InSize, PF_G16R16F, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV), TEXT("BveDLSS.Motion"));
		{
			FRDGTextureRef Velocity = Inputs.SceneVelocity.Texture ? Inputs.SceneVelocity.Texture : GSystemTextures.GetBlackDummy(GraphBuilder);
			FBveDLSSInputsCS::FParameters* P = GraphBuilder.AllocParameters<FBveDLSSInputsCS::FParameters>();
			P->View = View.ViewUniformBuffer;
			P->SceneColor = Inputs.SceneColor.Texture;
			P->SceneDepth = Inputs.SceneDepth.Texture;
			P->SceneVelocity = Velocity;
			P->ColorOffset = Inputs.SceneColor.ViewRect.Min;
			P->DepthOffset = Inputs.SceneDepth.ViewRect.Min;
			P->VelocityOffset = Inputs.SceneVelocity.Texture ? Inputs.SceneVelocity.ViewRect.Min : FIntPoint::ZeroValue;
			P->VelocityMax = Velocity->Desc.Extent - FIntPoint(1, 1);
			P->InputSize = InSize;
			P->OutColor = GraphBuilder.CreateUAV(Color);
			P->OutDepth = GraphBuilder.CreateUAV(Depth);
			P->OutMotion = GraphBuilder.CreateUAV(Motion);
			TShaderMapRef<FBveDLSSInputsCS> Shader(GetGlobalShaderMap(View.GetFeatureLevel()));
			FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("BveDLSS inputs %dx%d", InSize.X, InSize.Y), Shader, P,
				FComputeShaderUtils::GetGroupCount(InSize, FIntPoint(8, 8)));
		}

		// 2. DLSS
		BveStreamline::FFrame Frame;
		Frame.Viewport = View.StereoViewIndex == 1 ? 1u : 0u;  // right eye; mono and left are 0
		Frame.FrameIndex = uint32(GFrameCounterRenderThread);
		Frame.InputSize = InSize;
		Frame.OutputSize = OutSize;
		Frame.Mode = Mode;
		Frame.PreExposure = Inputs.PreExposure > 0.f ? Inputs.PreExposure : 1.f;
		Frame.bReset = View.bCameraCut || !Prev || Prev->OutputSize != OutSize;
		Frame.Jitter = Inputs.TemporalJitterPixels;
		const FMatrix PrevViewProj = Prev ? Prev->ViewProjNoAA : ViewProjNoAA;
		ToFloats(View.ViewMatrices.GetViewToClipNoAA(), Frame.ViewToClip);
		ToFloats(View.ViewMatrices.ComputeInvProjectionNoAAMatrix(), Frame.ClipToView);
		ToFloats(ViewProjNoAA.Inverse() * PrevViewProj, Frame.ClipToPrevClip);
		ToFloats(PrevViewProj.Inverse() * ViewProjNoAA, Frame.PrevClipToClip);
		const FMatrix& ViewToWorld = View.ViewMatrices.GetViewToWorld();
		Frame.CameraRight = FVector3f(FVector(ViewToWorld.M[0][0], ViewToWorld.M[0][1], ViewToWorld.M[0][2]).GetSafeNormal());
		Frame.CameraUp = FVector3f(FVector(ViewToWorld.M[1][0], ViewToWorld.M[1][1], ViewToWorld.M[1][2]).GetSafeNormal());
		Frame.CameraFwd = FVector3f(FVector(ViewToWorld.M[2][0], ViewToWorld.M[2][1], ViewToWorld.M[2][2]).GetSafeNormal());
		Frame.CameraPos = FVector3f(View.ViewMatrices.GetViewOrigin());
		Frame.Near = FMath::Max(View.NearClippingDistance, 0.01f);
		Frame.Far = 1.e7f;  // reversed infinite depth: no far plane
		const float P11 = float(View.ViewMatrices.GetViewToClipNoAA().M[1][1]);
		Frame.FovY = P11 > 0.f ? 2.f * FMath::Atan(1.f / P11) : 1.f;
		Frame.Aspect = float(OutSize.X) / float(FMath::Max(OutSize.Y, 1));
		Frame.InputState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;  // ERHIAccess::SRVCompute
		Frame.OutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;         // ERHIAccess::UAVCompute

		FBveDLSSPassParameters* PassParameters = GraphBuilder.AllocParameters<FBveDLSSPassParameters>();
		PassParameters->Color = Color;
		PassParameters->Depth = Depth;
		PassParameters->Motion = Motion;
		PassParameters->Output = Output;
		GraphBuilder.AddPass(RDG_EVENT_NAME("BveDLSS mode %u %dx%d -> %dx%d", uint32(Mode), InSize.X, InSize.Y, OutSize.X, OutSize.Y), PassParameters,
			ERDGPassFlags::Compute | ERDGPassFlags::NeverCull,
			[PassParameters, Frame](FRHICommandListImmediate& RHICmdList)
			{
				FRHITexture* const Textures[4] = {PassParameters->Color->GetRHI(), PassParameters->Depth->GetRHI(), PassParameters->Motion->GetRHI(),
					PassParameters->Output->GetRHI()};
				RHICmdList.EnqueueLambda(TEXT("BveDLSS"), [Frame, Textures](FRHICommandListBase& Cmd) mutable
				{
					ID3D12DynamicRHI* D3D = GetID3D12DynamicRHI();
					// the engine's own barriers first (they are batched until a draw or dispatch)
					D3D->RHIFlushResourceBarriers(Cmd, 0);
					for (FRHITexture* T : Textures)
					{
						D3D->RHIUpdateResourceResidency(Cmd, 0, T);
					}
					Frame.CommandList = D3D->RHIGetGraphicsCommandList(Cmd, 0);
					Frame.Color = D3D->RHIGetResource(Textures[0]);
					Frame.Depth = D3D->RHIGetResource(Textures[1]);
					Frame.Motion = D3D->RHIGetResource(Textures[2]);
					Frame.Output = D3D->RHIGetResource(Textures[3]);
					BveStreamline::Evaluate(Frame);
					// Streamline changed the command list's root signature, descriptor heaps and pipeline
					// (manual hooking: it cannot put them back itself)
					D3D->RHIFinishExternalComputeWork(Cmd, 0, Frame.CommandList);
					// the end of Streamline's frame (no swap chain Present here to run it)
					BveStreamline::EndFrame();
				});
			});
		return Outputs;
	}

	// ---------------- the view extension that hands the upscaler to the main view ----------------

	class FBveDLSSViewExtension final : public FSceneViewExtensionBase
	{
	public:
		FBveDLSSViewExtension(const FAutoRegister& AutoRegister) : FSceneViewExtensionBase(AutoRegister) {}

		virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override {}
		virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override {}
		virtual void BeginRenderViewFamily(FSceneViewFamily& InViewFamily) override
		{
			// One view, or the two eyes of a headset (VR, docs/VR.md): AddPasses runs per view and
			// each eye gets its own Streamline viewport, so DLSS scales both eyes. (This used to
			// refuse anything but one view, which left VR on the engine's TSR.)
			if (!GEnabled.load() || !BveStreamline::IsSupported() || InViewFamily.GetTemporalUpscalerInterface() != nullptr ||
				(InViewFamily.Views.Num() != 1 && InViewFamily.Views.Num() != 2) ||
				!InViewFamily.EngineShowFlags.PostProcessing || !InViewFamily.EngineShowFlags.AntiAliasing)
			{
				return;
			}
			if (InViewFamily.Views.Num() == 2)
			{
				static std::atomic<bool> bToldStereo{false};
				if (!bToldStereo.exchange(true))
				{
					UE_LOG(LogBveDLSS, Display, TEXT("installed DLSS: stereo view family (VR) - scaling both eyes"));
				}
			}
			const FSceneView* V = InViewFamily.Views[0];
			// the game's own view only: scene captures and reflection captures keep the engine's way
			if (!V || V->bIsSceneCapture || V->bIsReflectionCapture || V->bIsPlanarReflection || !V->State)
			{
				return;
			}
			InViewFamily.SetTemporalUpscalerInterface(new FBveDLSSUpscaler());
		}
	};

	TSharedPtr<FBveDLSSViewExtension, ESPMode::ThreadSafe> GViewExtension;
}

// ---------------- public ----------------

namespace BveDLSS
{
	bool IsLoaded() { return BveStreamline::IsLoaded(); }
	bool IsSupported() { return BveStreamline::IsSupported(); }
	void SetEnabled(bool bOn)
	{
		if (GEnabled.exchange(bOn) != bOn)
		{
			UE_LOG(LogBveDLSS, Display, TEXT("installed DLSS %s"), bOn ? TEXT("on") : TEXT("off"));
		}
	}
	bool IsEnabled() { return GEnabled.load(); }
	FString Describe() { return GStatus; }
}

// ---------------- the module ----------------

class FBveDLSSModule final : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("BveDLSS"));
		if (Plugin.IsValid())
		{
			AddShaderSourceDirectoryMapping(TEXT("/Plugin/BveDLSS"), FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders")));
		}
		FString Dir;
		if (!FParse::Value(FCommandLine::Get(), TEXT("-BlDlssDir="), Dir) || Dir.IsEmpty())
		{
			UE_LOG(LogBveDLSS, Log, TEXT("installed DLSS: %s"), *GStatus);
			return;
		}
		FString Why;
		if (!BveStreamline::Load(Dir, Why))
		{
			GStatus = FString::Printf(TEXT("not loaded: %s"), *Why);
			UE_LOG(LogBveDLSS, Warning, TEXT("installed DLSS (%s): %s"), *Dir, *GStatus);
			return;
		}
		GStatus = FString::Printf(TEXT("Streamline loaded from %s"), *Dir);
		UE_LOG(LogBveDLSS, Display, TEXT("installed DLSS: %s"), *GStatus);
		// NVIDIA's own DLSS plug-in, where the application was built with it (the development package),
		// must not load NGX as well: it reads -ngxdisable at its start (PostEngineInit, after this module;
		// r.NGX.Enable.AllowCommandLine=1 in DefaultEngine.ini lets it)
		FCommandLine::Append(TEXT(" -ngxdisable"));
		PostEngineInitHandle = FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FBveDLSSModule::OnPostEngineInit);
		PreExitHandle = FCoreDelegates::OnEnginePreExit.AddRaw(this, &FBveDLSSModule::OnPreExit);
	}

	virtual void ShutdownModule() override
	{
		FCoreDelegates::GetOnPostEngineInit().Remove(PostEngineInitHandle);
		FCoreDelegates::OnEnginePreExit.Remove(PreExitHandle);
	}

private:
	FDelegateHandle PostEngineInitHandle, PreExitHandle;

	void OnPostEngineInit()
	{
		if (!GDynamicRHI || RHIGetInterfaceType() != ERHIInterfaceType::D3D12)
		{
			GStatus = TEXT("loaded, but the engine does not draw with Direct3D 12");
			UE_LOG(LogBveDLSS, Warning, TEXT("installed DLSS: %s"), *GStatus);
			return;
		}
		ID3D12Device* Device = GetID3D12DynamicRHI()->RHIGetDevice(0);
		const LUID Luid = Device->GetAdapterLuid();
		FString Why;
		if (!BveStreamline::SetDevice(Device, &Luid, sizeof Luid, Why))
		{
			GStatus = FString::Printf(TEXT("loaded, not usable: %s"), *Why);
			UE_LOG(LogBveDLSS, Warning, TEXT("installed DLSS: %s"), *GStatus);
			return;
		}
		GStatus = FString::Printf(TEXT("ready (%s)"), *BveStreamline::Versions());
		UE_LOG(LogBveDLSS, Display, TEXT("installed DLSS: %s"), *GStatus);
		GViewExtension = FSceneViewExtensions::NewExtension<FBveDLSSViewExtension>();
	}

	void OnPreExit()
	{
		GEnabled = false;
		GViewExtension.Reset();
		// Streamline goes before the device, after the graphics card finished what it was given
		ENQUEUE_RENDER_COMMAND(BveDLSSShutdown)([](FRHICommandListImmediate& RHICmdList)
		{
			RHICmdList.SubmitAndBlockUntilGPUIdle();
			BveStreamline::Shutdown();
		});
		FlushRenderingCommands();
	}
};

IMPLEMENT_MODULE(FBveDLSSModule, BveDLSS)
