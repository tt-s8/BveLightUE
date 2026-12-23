// NVIDIA Streamline for DLSS super resolution, loaded by hand from the folder the user installed it in
// (docs/DLSS.md). Manual hooking: Streamline sees no swap chain and no proxy of the engine's command
// lists; it gets the engine's device (slSetD3DDevice) and, per frame, the native command list and the
// four images with their states. The images are handed to slEvaluateFeature as "local" tags, so that
// nothing is kept from one frame to the next (the global tags would wait for a Present that this
// application, drawing off screen, never makes).
// Streamline still needs to see the end of each frame: its common plug-in counts frames and frees what
// it no longer needs in its Present hook ("presentCommon"; without it memory grows, and Streamline
// logs "presentCommon() was not observed"). With a swap chain that hook runs inside the proxy's
// Present; this application has none, so EndFrame calls the common plug-in's two Present hooks itself,
// once per frame, the way the proxy does (sl.interposer dxgiSwapchain.cpp DXGISwapChain::Present).
// sl.common is the only plug-in loaded here that hooks Present (sl.dlss and sl.pcl hook nothing).
#include "BveDLSSStreamline.h"

#include "HAL/PlatformProcess.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"

#include "Windows/AllowWindowsPlatformTypes.h"
#include "Windows/AllowWindowsPlatformAtomics.h"
THIRD_PARTY_INCLUDES_START
#include <d3d12.h>
#include <dxgi.h>
#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_helpers.h>
#include <sl_security.h>  // verifyEmbeddedSignature (defined in the header: this file only)
THIRD_PARTY_INCLUDES_END
#include "Windows/HideWindowsPlatformAtomics.h"
#include "Windows/HideWindowsPlatformTypes.h"

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogBveStreamline, Log, All);

namespace BveStreamline
{
namespace
{
	HMODULE GModule = nullptr;
	bool bLoaded = false;
	bool bSupported = false;
	FString VersionText;

	PFun_slInit* p_slInit = nullptr;
	PFun_slShutdown* p_slShutdown = nullptr;
	PFun_slIsFeatureSupported* p_slIsFeatureSupported = nullptr;
	PFun_slGetFeatureVersion* p_slGetFeatureVersion = nullptr;
	PFun_slGetFeatureFunction* p_slGetFeatureFunction = nullptr;
	PFun_slGetNewFrameToken* p_slGetNewFrameToken = nullptr;
	PFun_slSetConstants* p_slSetConstants = nullptr;
	PFun_slEvaluateFeature* p_slEvaluateFeature = nullptr;
	PFun_slFreeResources* p_slFreeResources = nullptr;
	PFun_slSetD3DDevice* p_slSetD3DDevice = nullptr;
	PFun_slDLSSGetOptimalSettings* p_slDLSSGetOptimalSettings = nullptr;
	PFun_slDLSSSetOptions* p_slDLSSSetOptions = nullptr;
	PFun_slDLSSGetState* p_slDLSSGetState = nullptr;

	// sl.common's Present hooks (its slGetPluginFunction table, as the interposer reads it:
	// sl.plugin-manager pluginManager.cpp; the functions: sl.common commonInterface.cpp)
	using FGetPluginFunction = void*(const char* Name);
	using FPresentBefore = HRESULT(IDXGISwapChain* SwapChain, UINT SyncInterval, UINT Flags, bool& Skip);
	using FPresentAfter = HRESULT(UINT Flags);
	FPresentBefore* p_PresentBefore = nullptr;
	FPresentAfter* p_PresentAfter = nullptr;

	// One viewport per eye (VR, docs/VR.md): 0 = mono / left, 1 = right. Each keeps its own DLSS
// history; the frame token is shared by the two eyes of a frame.
const sl::ViewportHandle GViewports[2] = {sl::ViewportHandle{0u}, sl::ViewportHandle{1u}};
bool bEndFramePending = false;  // an Evaluate happened since the last EndFrame (RHI thread only)
	// Our own project id (no NVIDIA application id): the same as d3d9.dll's (src/BveLightUE/src/streamline.cpp)
	const char GProjectId[] = "6b0f7d1e-3c52-4c8e-9a51-2f6e0b9d4a17";

	// Streamline's messages: warnings and errors always (the first few hundred, then every 200th: one
	// per frame must not fill the disk), information only at the start. Any thread.
	void OnLog(sl::LogType Type, const char* Msg)
	{
		static std::atomic<int32> Count{0}, Infos{0};
		if (Type == sl::LogType::eInfo && Infos++ >= 40)
		{
			return;
		}
		const int32 N = Count++;
		if (N >= 300 && N % 200 != 0)
		{
			return;
		}
		FString S = UTF8_TO_TCHAR(Msg ? Msg : "");
		S.TrimEndInline();
		if (Type == sl::LogType::eError)
		{
			UE_LOG(LogBveStreamline, Warning, TEXT("sl ERROR: %s"), *S);
		}
		else
		{
			UE_LOG(LogBveStreamline, Log, TEXT("sl %s: %s"), Type == sl::LogType::eWarn ? TEXT("warn") : TEXT("info"), *S);
		}
	}

	template <typename F>
	bool Proc(const char* Name, F*& Out)
	{
		Out = reinterpret_cast<F*>(reinterpret_cast<void*>(::GetProcAddress(GModule, Name)));
		if (!Out)
		{
			UE_LOG(LogBveStreamline, Warning, TEXT("sl.interposer.dll has no %hs"), Name);
		}
		return Out != nullptr;
	}

	template <typename F>
	bool FeatureFn(sl::Feature Feature, const char* Name, F*& Out)
	{
		void* P = nullptr;
		const sl::Result R = p_slGetFeatureFunction(Feature, Name, P);
		Out = reinterpret_cast<F*>(P);
		if (R != sl::Result::eOk || !P)
		{
			UE_LOG(LogBveStreamline, Warning, TEXT("%hs not available (%hs)"), Name, sl::getResultAsStr(R));
			return false;
		}
		return true;
	}

	sl::float4x4 ToSl(const float* M)
	{
		sl::float4x4 R;
		for (int32 I = 0; I < 4; ++I)
		{
			R.setRow(I, sl::float4(M[I * 4 + 0], M[I * 4 + 1], M[I * 4 + 2], M[I * 4 + 3]));
		}
		return R;
	}

	sl::float3 ToSl(const FVector3f& V) { return sl::float3(V.X, V.Y, V.Z); }

	// a failure once in the log, then every 600th time (Streamline's own message comes with it)
	void Failed(const TCHAR* What, sl::Result R)
	{
		static std::atomic<int32> Count{0};
		const int32 N = Count++;
		if (N < 5 || N % 600 == 0)
		{
			UE_LOG(LogBveStreamline, Warning, TEXT("%s failed: %hs (%d times so far)"), What, sl::getResultAsStr(R), N + 1);
		}
	}
}

void RunEndFrame();  // defined below (BveStreamline scope, not the anonymous namespace above)

bool Load(const FString& Dir, FString& OutWhy)
{
	if (bLoaded)
	{
		return true;
	}
	const FString Folder = FPaths::ConvertRelativePathToFull(Dir);
	// what this module needs; frame generation's DLLs in the same folder are d3d9.dll's
	for (const TCHAR* File : {TEXT("sl.interposer.dll"), TEXT("sl.common.dll"), TEXT("sl.dlss.dll"), TEXT("nvngx_dlss.dll")})
	{
		if (!FPaths::FileExists(FPaths::Combine(Folder, File)))
		{
			OutWhy = FString::Printf(TEXT("%s is not in %s"), File, *Folder);
			return false;
		}
	}
	// NVIDIA's rule for Streamline: load only DLLs they signed. The interposer checks its plug-ins
	// itself; these two are checked here as well, before anything of them runs.
	for (const TCHAR* File : {TEXT("sl.interposer.dll"), TEXT("sl.common.dll"), TEXT("sl.dlss.dll")})
	{
		const FString Path = FPaths::ConvertRelativePathToFull(FPaths::Combine(Folder, File)).Replace(TEXT("/"), TEXT("\\"));
		if (!sl::security::verifyEmbeddedSignature(*Path))
		{
			OutWhy = FString::Printf(TEXT("%s does not carry NVIDIA's signature - not loaded"), File);
			return false;
		}
	}
	const FString Interposer = FPaths::Combine(Folder, TEXT("sl.interposer.dll")).Replace(TEXT("/"), TEXT("\\"));
	GModule = ::LoadLibraryExW(*Interposer, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!GModule)
	{
		OutWhy = FString::Printf(TEXT("sl.interposer.dll could not be loaded (error %u)"), ::GetLastError());
		return false;
	}
	if (!Proc("slInit", p_slInit) || !Proc("slShutdown", p_slShutdown) || !Proc("slIsFeatureSupported", p_slIsFeatureSupported) ||
		!Proc("slGetFeatureVersion", p_slGetFeatureVersion) || !Proc("slGetFeatureFunction", p_slGetFeatureFunction) ||
		!Proc("slGetNewFrameToken", p_slGetNewFrameToken) || !Proc("slSetConstants", p_slSetConstants) ||
		!Proc("slEvaluateFeature", p_slEvaluateFeature) || !Proc("slFreeResources", p_slFreeResources) ||
		!Proc("slSetD3DDevice", p_slSetD3DDevice))
	{
		OutWhy = TEXT("sl.interposer.dll lacks functions (another Streamline version?)");
		return false;
	}

	// kept alive for Streamline (it keeps the pointers)
	static FString PluginDir, LogDir;
	static const wchar_t* Paths[1];
	PluginDir = Folder.Replace(TEXT("/"), TEXT("\\"));
	LogDir = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectLogDir(), TEXT("Streamline"))).Replace(TEXT("/"), TEXT("\\"));
	IFileManager::Get().MakeDirectory(*LogDir, true);
	Paths[0] = *PluginDir;
	static const sl::Feature Features[] = {sl::kFeatureDLSS};

	sl::Preferences Pref{};
	Pref.showConsole = false;
	Pref.logLevel = sl::LogLevel::eDefault;
	Pref.pathsToPlugins = Paths;
	Pref.numPathsToPlugins = 1;
	Pref.pathToLogsAndData = *LogDir;
	Pref.logMessageCallback = OnLog;
	// Manual hooking: Streamline hooks nothing of the engine. Not set (on by default otherwise):
	// eAllowOTA and eLoadDownloadedPlugins - Streamline must not download anything. Not set either:
	// eUseFrameBasedResourceTagging, whose tags are freed at a Present (there is none here).
	Pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking;
	Pref.featuresToLoad = Features;
	Pref.numFeaturesToLoad = 1;
	Pref.applicationId = 0;
	Pref.engine = sl::EngineType::eUnreal;
	Pref.engineVersion = "5.8";
	Pref.projectId = GProjectId;
	Pref.renderAPI = sl::RenderAPI::eD3D12;
	const sl::Result R = p_slInit(Pref, sl::kSDKVersion);
	if (R != sl::Result::eOk)
	{
		OutWhy = FString::Printf(TEXT("slInit failed: %hs"), sl::getResultAsStr(R));
		return false;
	}
	// the common plug-in's Present hooks (see the top): slInit has loaded it from this folder
	const FString Common = FPaths::Combine(Folder, TEXT("sl.common.dll")).Replace(TEXT("/"), TEXT("\\"));
	if (HMODULE CommonModule = ::GetModuleHandleW(*Common))
	{
		if (FGetPluginFunction* Get = reinterpret_cast<FGetPluginFunction*>(reinterpret_cast<void*>(::GetProcAddress(CommonModule, "slGetPluginFunction"))))
		{
			p_PresentBefore = reinterpret_cast<FPresentBefore*>(Get("slHookPresent"));
			p_PresentAfter = reinterpret_cast<FPresentAfter*>(Get("slHookAfterPresent"));
		}
	}
	if (!p_PresentBefore || !p_PresentAfter)
	{
		// without them Streamline would never free what it no longer needs: not used at all
		p_slShutdown();
		p_PresentBefore = nullptr;
		p_PresentAfter = nullptr;
		OutWhy = TEXT("sl.common.dll has no Present hooks (another Streamline version?) - not used");
		return false;
	}
	bLoaded = true;
	return true;
}

bool IsLoaded() { return bLoaded; }
bool IsSupported() { return bSupported; }
FString Versions() { return VersionText; }

bool SetDevice(ID3D12Device* Device, const void* AdapterLuid, uint32 LuidBytes, FString& OutWhy)
{
	if (!bLoaded)
	{
		OutWhy = TEXT("Streamline is not loaded");
		return false;
	}
	sl::Result R = p_slSetD3DDevice(Device);
	if (R != sl::Result::eOk)
	{
		OutWhy = FString::Printf(TEXT("slSetD3DDevice failed: %hs"), sl::getResultAsStr(R));
		return false;
	}
	sl::AdapterInfo Adapter{};
	Adapter.deviceLUID = static_cast<uint8_t*>(const_cast<void*>(AdapterLuid));
	Adapter.deviceLUIDSizeInBytes = LuidBytes;
	R = p_slIsFeatureSupported(sl::kFeatureDLSS, Adapter);
	if (R != sl::Result::eOk)
	{
		OutWhy = FString::Printf(TEXT("DLSS is not supported here: %hs"), sl::getResultAsStr(R));
		return false;
	}
	sl::FeatureVersion Ver{};
	if (p_slGetFeatureVersion(sl::kFeatureDLSS, Ver) == sl::Result::eOk)
	{
		VersionText = FString::Printf(TEXT("Streamline %d.%d.%d (headers), sl.dlss %hs, NGX %hs"), SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH,
			Ver.versionSL.toStr().c_str(), Ver.versionNGX.toStr().c_str());
	}
	if (!FeatureFn(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", p_slDLSSGetOptimalSettings) ||
		!FeatureFn(sl::kFeatureDLSS, "slDLSSSetOptions", p_slDLSSSetOptions) ||
		!FeatureFn(sl::kFeatureDLSS, "slDLSSGetState", p_slDLSSGetState))
	{
		OutWhy = TEXT("the DLSS plug-in of Streamline lacks functions");
		return false;
	}
	bSupported = true;
	return true;
}

bool GetRange(EMode Mode, FIntPoint Output, FIntPoint& OutMin, FIntPoint& OutMax, FIntPoint& OutOptimal)
{
	if (!bSupported)
	{
		return false;
	}
	sl::DLSSOptions Options{};
	Options.mode = static_cast<sl::DLSSMode>(Mode);
	Options.outputWidth = uint32(Output.X);
	Options.outputHeight = uint32(Output.Y);
	sl::DLSSOptimalSettings S{};
	if (p_slDLSSGetOptimalSettings(Options, S) != sl::Result::eOk || S.optimalRenderWidth == 0)
	{
		return false;
	}
	OutMin = FIntPoint(int32(S.renderWidthMin), int32(S.renderHeightMin));
	OutMax = FIntPoint(int32(S.renderWidthMax), int32(S.renderHeightMax));
	OutOptimal = FIntPoint(int32(S.optimalRenderWidth), int32(S.optimalRenderHeight));
	return true;
}

bool Evaluate(const FFrame& F)
{
	if (!bSupported || !F.CommandList)
	{
		return false;
	}
	if (F.FrameIndex != 0)
	{
		// the first eye of a new frame: the previous frame ends here, once (both eyes of a frame
		// carry the same FrameIndex, so the second eye does not end it early)
		static uint32 CurrentFrameIndex = 0;
		if (F.FrameIndex != CurrentFrameIndex)
		{
			if (bEndFramePending)
			{
				RunEndFrame();
			}
			CurrentFrameIndex = F.FrameIndex;
		}
	}
	static uint32 FrameIndex = 0;
	sl::FrameToken* Token = nullptr;
	const uint32 Index = F.FrameIndex != 0 ? F.FrameIndex : ++FrameIndex;
	sl::Result R = p_slGetNewFrameToken(Token, &Index);
	if (R != sl::Result::eOk || !Token)
	{
		Failed(TEXT("slGetNewFrameToken"), R);
		return false;
	}

	sl::Constants C{};
	C.cameraViewToClip = ToSl(F.ViewToClip);
	C.clipToCameraView = ToSl(F.ClipToView);
	static const float Identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
	C.clipToLensClip = ToSl(Identity);
	C.clipToPrevClip = ToSl(F.ClipToPrevClip);
	C.prevClipToClip = ToSl(F.PrevClipToClip);
	C.jitterOffset = sl::float2(F.Jitter.X, F.Jitter.Y);
	C.mvecScale = sl::float2(1.f, 1.f);  // the motion is in UV units already
	C.cameraPinholeOffset = sl::float2(0.f, 0.f);
	C.cameraPos = ToSl(F.CameraPos);
	C.cameraUp = ToSl(F.CameraUp);
	C.cameraRight = ToSl(F.CameraRight);
	C.cameraFwd = ToSl(F.CameraFwd);
	C.cameraNear = F.Near;
	C.cameraFar = F.Far;
	C.cameraFOV = F.FovY;
	C.cameraAspectRatio = F.Aspect;
	C.depthInverted = sl::Boolean::eTrue;
	C.cameraMotionIncluded = sl::Boolean::eTrue;
	C.motionVectors3D = sl::Boolean::eFalse;
	C.reset = F.bReset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	C.orthographicProjection = sl::Boolean::eFalse;
	C.motionVectorsDilated = sl::Boolean::eFalse;
	C.motionVectorsJittered = sl::Boolean::eFalse;
	const sl::ViewportHandle& Viewport = GViewports[F.Viewport < 2 ? F.Viewport : 0];
	R = p_slSetConstants(C, *Token, Viewport);
	if (R != sl::Result::eOk)
	{
		Failed(TEXT("slSetConstants"), R);
		return false;
	}

	sl::DLSSOptions O{};
	O.mode = static_cast<sl::DLSSMode>(F.Mode);
	O.outputWidth = uint32(F.OutputSize.X);
	O.outputHeight = uint32(F.OutputSize.Y);
	O.preExposure = F.PreExposure;
	O.exposureScale = 1.f;
	O.colorBuffersHDR = sl::Boolean::eTrue;
	// DLSS measures the exposure itself: the engine's eye adaptation is in a form of its own
	O.useAutoExposure = sl::Boolean::eTrue;
	R = p_slDLSSSetOptions(Viewport, O);
	if (R != sl::Result::eOk)
	{
		Failed(TEXT("slDLSSSetOptions"), R);
		return false;
	}

	sl::Resource Color(sl::ResourceType::eTex2d, F.Color, F.InputState);
	sl::Resource Depth(sl::ResourceType::eTex2d, F.Depth, F.InputState);
	sl::Resource Motion(sl::ResourceType::eTex2d, F.Motion, F.InputState);
	sl::Resource Output(sl::ResourceType::eTex2d, F.Output, F.OutputState);
	const sl::Extent In{0u, 0u, uint32(F.InputSize.X), uint32(F.InputSize.Y)};
	const sl::Extent Out{0u, 0u, uint32(F.OutputSize.X), uint32(F.OutputSize.Y)};
	sl::ResourceTag Tags[4] = {
		sl::ResourceTag(&Color, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &In),
		sl::ResourceTag(&Depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &In),
		sl::ResourceTag(&Motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &In),
		sl::ResourceTag(&Output, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &Out),
	};
	const sl::BaseStructure* Inputs[] = {&Viewport, &Tags[0], &Tags[1], &Tags[2], &Tags[3]};
	R = p_slEvaluateFeature(sl::kFeatureDLSS, *Token, Inputs, UE_ARRAY_COUNT(Inputs), reinterpret_cast<sl::CommandBuffer*>(F.CommandList));
	if (R != sl::Result::eOk)
	{
		Failed(TEXT("slEvaluateFeature (DLSS)"), R);
		return false;
	}
	bEndFramePending = true;
	return true;
}

void RunEndFrame()
{
	bEndFramePending = false;
	if (!bSupported)
	{
		return;
	}
	// what the proxy swap chain's Present does around the real Present (there is none here)
	bool bSkip = false;
	const HRESULT Before = p_PresentBefore(nullptr, 0, 0, bSkip);
	const HRESULT After = p_PresentAfter(0);
	if (FAILED(Before) || FAILED(After))
	{
		Failed(TEXT("sl.common Present hooks"), sl::Result::eErrorInvalidState);
	}
}

void EndFrame()
{
	// Deferred while frames keep coming (see Evaluate); the module calls this after each
	// Evaluate as before, and Shutdown runs the last one.
}

uint64 EstimatedVramBytes()
{
	if (!bSupported)
	{
		return 0;
	}
	sl::DLSSState S{};
	return p_slDLSSGetState(GViewports[0], S) == sl::Result::eOk ? S.estimatedVRAMUsageInBytes : 0;
}

void FreeResources()
{
	if (bSupported)
	{
		p_slFreeResources(sl::kFeatureDLSS, GViewports[0]);
		p_slFreeResources(sl::kFeatureDLSS, GViewports[1]);
	}
}

void Shutdown()
{
	RunEndFrame();
	if (bLoaded)
	{
		const sl::Result R = p_slShutdown();
		UE_LOG(LogBveStreamline, Log, TEXT("slShutdown: %hs"), sl::getResultAsStr(R));
	}
	bLoaded = false;
	bSupported = false;
	p_PresentBefore = nullptr;
	p_PresentAfter = nullptr;
}
}  // namespace BveStreamline
