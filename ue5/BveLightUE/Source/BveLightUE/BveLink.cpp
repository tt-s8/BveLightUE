#include "BveLink.h"
#include "BveVr.h"
#include "BveObjectMotion.h"

#include "Engine/Engine.h"
#include "Engine/Texture2D.h"
#include "TextureResource.h"
#include "Framework/Application/SlateApplication.h"
#include "ID3D12DynamicRHI.h"
#include "Misc/CommandLine.h"
#include "PooledRenderTarget.h"
#include "PostProcess/PostProcessMaterialInputs.h"
#include "RHICommandList.h"
#include "RHIStaticStates.h"
#include "RHIUtilities.h"
#include "RenderGraphBuilder.h"
#include "RenderingThread.h"
#include "Rendering/SlateRenderer.h"
#include "SceneTexturesConfig.h"
#include "SceneView.h"
#include "ScreenPass.h"
#include "Slate/SlateViewportProvider.h"
#include "Templates/TypeCompatibleBytes.h"

#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include <dxgi1_6.h>  // EngineAdapterIndex
#include "Windows/HideWindowsPlatformTypes.h"
#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogBveLink, Log, All);

// ---------------------------------------------------------------- projection

void FBveViewExtension::SetBveProjection(const float* P)
{
	// Direct3D 9 and Unreal view space agree (x right, y up, z forward; row vectors), so the
	// x / y terms carry over, including the off-centre terms in the third row. Depth is replaced
	// by Unreal's reversed-Z projection with an infinite far plane.
	FMatrix M(EForceInit::ForceInitToZero);
	M.M[0][0] = P[0];
	M.M[1][1] = P[5];
	M.M[2][0] = P[8];
	M.M[2][1] = P[9];
	M.M[2][3] = 1.0;
	M.M[3][2] = 10.0;  // near plane, cm
	Projection = M;
	bValid = true;
}

void FBveViewExtension::SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView)
{
	if (CutFrames > 0)
	{
		--CutFrames;
		InView.bCameraCut = true;
	}
}

void FBveViewExtension::SetupViewProjectionMatrix(FSceneViewProjectionData& InOutProjectionData)
{
	// VR display (docs/VR.md): each eye keeps the headset's projection. (SetBveProjection is not
	// called in that mode either, so bValid stays false; this is the second lock on the door.)
	if (bValid && !BveVr::Enabled())
	{
		InOutProjectionData.ProjectionMatrix = Projection;
	}
}

// Render thread. The two overrides below only log once; with them in place the engine called
// SubscribeToPostProcessingPass reliably (2026-11-30: without them it was not called in two runs out of
// two, with them in every run since - not understood, see docs/FRAMEGEN.md).
void FBveViewExtension::PreRenderViewFamily_RenderThread(FRDGBuilder& GraphBuilder, FSceneViewFamily& InViewFamily)
{
	static int32 Logged = 0;
	if (Logged < 1)
	{
		++Logged;
		UE_LOG(LogBveLink, Display, TEXT("render thread: view family with %d views, post-processing %d"), InViewFamily.Views.Num(),
			InViewFamily.EngineShowFlags.PostProcessing ? 1 : 0);
	}
}

// Render thread, after the view's post-processing. The engine reads its metering back for its own use
// (pre-exposure); the view hands it on, and the scene actor makes the exposure from it (stage 2,
// BveSceneActor.h). The renderer writes the luminance and the exposure together on this thread
// (PostProcessEyeAdaptation.cpp), so reading both here gives a pair from one read-back; the old read in
// SetupView ran on the game thread while the render thread could be writing (review 2026-12-02, item 5).
void FBveViewExtension::PostRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView)
{
	// only the game view: captures have their own view state and exposure
	if (InView.bIsSceneCapture || InView.bIsReflectionCapture || InView.bIsPlanarReflection)
	{
		return;
	}
	const float Luminance = InView.GetLastAverageSceneLuminance();
	const float Scale = InView.GetLastEyeAdaptationExposure();
	if (Luminance <= 0.f && Scale <= 0.f)
	{
		return;  // nothing read back yet (or the history was reset): the last pair stays
	}
	// A value of 0 inside the pair means "not available"; the actor then keeps what it had for that value.
	// (FMath::Max also turns a NaN into 0.)
	const uint64 Packed = ((uint64)BitCast<uint32>(FMath::Max(Luminance, 0.f)) << 32)
		| BitCast<uint32>(FMath::Max(Scale, 0.f));
	ExposurePair.store(Packed, std::memory_order_release);
}

FBveViewExtension::FExposureSample FBveViewExtension::GetExposureSample() const
{
	const uint64 Packed = ExposurePair.load(std::memory_order_acquire);
	FExposureSample S;
	S.ExposureScale = BitCast<float>((uint32)(Packed & 0xFFFFFFFFull));
	S.MeteredLuminance = BitCast<float>((uint32)(Packed >> 32));
	return S;
}

void FBveViewExtension::PostRenderBasePassDeferred_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView,
	const FRenderTargetBindingSlots& RenderTargets, TRDGUniformBufferRef<FSceneTextureUniformParameters> SceneTextures)
{
	static int32 Logged = 0;
	if (Logged < 1)
	{
		++Logged;
		UE_LOG(LogBveLink, Display, TEXT("render thread: after the base pass, depth target %d"), RenderTargets.DepthStencil.GetTexture() ? 1 : 0);
	}
}

// Render thread. Before depth of field the scene colour is still at the render resolution (DLSS
// upscales later), and its rectangle is the one the depth is drawn in - which is why the depth is
// taken here and not after the base pass, where the view's rectangle is not public.
void FBveViewExtension::SubscribeToPostProcessingPass(EPostProcessingPass Pass, const FSceneView& InView,
	FPostProcessingPassDelegateArray& InOutPassCallbacks, bool bIsPassEnabled)
{
	if (Pass != EPostProcessingPass::BeforeDOF)
	{
		return;
	}
	static int32 Logged = 0;
	if (Logged < 1)
	{
		++Logged;
		UE_LOG(LogBveLink, Display, TEXT("post-processing subscription: depth wanted %d, capture %d reflection %d planar %d"),
			FBveLink::RT_WithDepth() ? 1 : 0, InView.bIsSceneCapture ? 1 : 0, InView.bIsReflectionCapture ? 1 : 0, InView.bIsPlanarReflection ? 1 : 0);
	}
	if (!FBveLink::RT_WithDepth())
	{
		return;
	}
	if (InView.bIsSceneCapture || InView.bIsReflectionCapture || InView.bIsPlanarReflection)
	{
		return;
	}
	InOutPassCallbacks.Add(FPostProcessingPassDelegate::CreateLambda(
		[](FRDGBuilder& GraphBuilder, const FSceneView& View, const FPostProcessMaterialInputs& Inputs) -> FScreenPassTexture
		{
			FBveLink* Link = FBveLink::RT_WithDepth();
			const FScreenPassTextureSlice SceneColor = Inputs.GetInput(EPostProcessMaterialInput::SceneColor);
			static int32 LoggedPass = 0;
			if (LoggedPass < 2)
			{
				++LoggedPass;
				UE_LOG(LogBveLink, Display, TEXT("before depth of field: link %d, scene textures %d, rect %dx%d"), Link ? 1 : 0,
					Inputs.SceneTextures.SceneTextures ? 1 : 0, SceneColor.ViewRect.Width(), SceneColor.ViewRect.Height());
			}
			if (Link && Inputs.SceneTextures.SceneTextures)
			{
				const auto Scene = Inputs.SceneTextures.SceneTextures->GetParameters();
				Link->RT_CaptureDepth(GraphBuilder, View, Scene->SceneDepthTexture, Scene->GBufferVelocityTexture, SceneColor.ViewRect);
			}
			return Inputs.ReturnUntouchedSceneColorForPostProcessing(GraphBuilder);
		}));
}

// ---------------------------------------------------------------- shared memory

// This application's -graphicsadapter= for the adapter with this LUID (blformat.h's one number), counted as the
// engine counts the adapters under -gpupreference=2 (IDXGIFactory6's high-performance order where there is one, else
// IDXGIFactory1's order, every adapter counted) - whatever preference this start was given: BVE's d3d9.dll always starts the application
// again with -gpupreference=2 -graphicsadapter=<this number>, ahead of [UE] Args, and the engine takes the first of
// a switch given twice. -1 when it is not in the list, or the list cannot be read to its end.
// Counted in this process: Windows' graphics settings for this program can give it another order than BVE's
// process sees (d3d9.dll's gpuadapter.cpp).
static int32 EngineAdapterIndex(uint64 Luid)
{
	TRefCountPtr<IDXGIFactory1> Factory;
	if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(Factory.GetInitReference()))))
	{
		return -1;
	}
	TRefCountPtr<IDXGIFactory6> Factory6;
	Factory->QueryInterface(IID_PPV_ARGS(Factory6.GetInitReference()));  // (none before Windows 10 1803: IDXGIFactory1's order, as the engine)
	for (uint32 Index = 0;; ++Index)
	{
		TRefCountPtr<IDXGIAdapter1> Adapter;
		const HRESULT Hr = Factory6 ? Factory6->EnumAdapterByGpuPreference(Index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(Adapter.GetInitReference()))
			: Factory->EnumAdapters1(Index, Adapter.GetInitReference());
		if (FAILED(Hr) || !Adapter)
		{
			return -1;  // DXGI_ERROR_NOT_FOUND past the last adapter; any other failure ends the walk as well
		}
		DXGI_ADAPTER_DESC1 Desc{};
		if (SUCCEEDED(Adapter->GetDesc1(&Desc))
			&& ((uint64)Desc.AdapterLuid.LowPart | ((uint64)(uint32)Desc.AdapterLuid.HighPart << 32)) == Luid)
		{
			return (int32)Index;
		}
	}
}

TUniquePtr<FBveLink> FBveLink::Open(uint32 BvePid, int32* OutExitCode)
{
	TUniquePtr<FBveLink> L(new FBveLink());
	L->Pid = BvePid;
	auto MapBlock = [&](const TCHAR* Suffix, void*& Handle) -> uint8*
	{
		const FString Name = FString::Printf(TEXT("BveLightUE.%u.%s"), BvePid, Suffix);
		Handle = ::OpenFileMappingW(FILE_MAP_ALL_ACCESS, 0, *Name);
		if (!Handle)
		{
			UE_LOG(LogBveLink, Error, TEXT("cannot open %s (error %u)"), *Name, ::GetLastError());
			return nullptr;
		}
		return (uint8*)::MapViewOfFile(Handle, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	};
	L->Control = (blf::Control*)MapBlock(TEXT("ctrl"), L->CtrlMap);
	L->Res = MapBlock(TEXT("res"), L->ResMap);
	L->Frames = MapBlock(TEXT("frame"), L->FrameMap);
	if (!L->Control || !L->Res || !L->Frames)
	{
		return nullptr;
	}
	if (L->Control->magic != blf::kMagic)
	{
		UE_LOG(LogBveLink, Error, TEXT("the shared block of BVE process %u is not a BveLightUE block (magic 0x%08X)"), BvePid, L->Control->magic);
		return nullptr;
	}
	if (L->Control->version != blf::kLinkVersion)
	{
		// Tell the BVE side (blformat.h, "Version check"); the caller ends with blf::kExitLinkVersion.
		// Only a BVE side that has the two answer fields is written to, and only when its block really
		// reaches that far: the block of an older one ends before them (review 2026-12-04).
		MEMORY_BASIC_INFORMATION Region{};
		const SIZE_T AnswerEnd = offsetof(blf::Control, appResult) + sizeof(uint32);
		const bool bHasAnswerFields = L->Control->version >= blf::kAnswerSinceVersion
			&& ::VirtualQuery(L->Control, &Region, sizeof(Region)) == sizeof(Region)
			&& (SIZE_T)((uint8*)Region.BaseAddress + Region.RegionSize - (uint8*)L->Control) >= AnswerEnd;
		if (bHasAnswerFields)
		{
			L->Control->appLinkVersion = blf::kLinkVersion;
			L->Control->appResult = blf::APP_REFUSED;
		}
		UE_LOG(LogBveLink, Error, TEXT("link version mismatch: this application was built for link version %u, the d3d9.dll of BVE process %u speaks %u - install the application and the d3d9.dll of the same release"),
			blf::kLinkVersion, BvePid, L->Control->version);
		if (OutExitCode)
		{
			*OutExitCode = blf::kExitLinkVersion;
		}
		return nullptr;
	}
	// Everything of the link goes through the engine's Direct3D 12 RHI (GetID3D12DynamicRHI, whose check of the
	// RHI is compiled out of a shipping build): under another one (-dx11 or -vulkan in [UE] Args) it cannot link.
	if (!GDynamicRHI || RHIGetInterfaceType() != ERHIInterfaceType::D3D12)
	{
		UE_LOG(LogBveLink, Error, TEXT("this application runs on the %s RHI - the link to BVE process %u needs Direct3D 12 (no -dx11 or -vulkan in [UE] Args)"),
			GDynamicRHI ? GDynamicRHI->GetName() : TEXT("(no)"), BvePid);
		return nullptr;
	}
	// The shared textures and the fence open only on a device of the adapter BVE made them on (blformat.h,
	// "The graphics adapter"). BVE started this application with -graphicsadapter= for it; should the engine
	// still be on another one, it says so with its own number for the right one and ends, rather than trying
	// to open them every frame until BVE takes it for hung.
	if (const uint64 Want = L->Control->adapterLuid)
	{
		ID3D12DynamicRHI* D3D = GetID3D12DynamicRHI();
		ID3D12Device* Device = D3D ? D3D->RHIGetDevice(0) : nullptr;
		if (Device)
		{
			const LUID Have = Device->GetAdapterLuid();
			const uint64 Got = (uint64)Have.LowPart | ((uint64)(uint32)Have.HighPart << 32);
			if (Got != Want)
			{
				L->Control->appAdapterLuid = Got;
				L->Control->appAdapterIndex = EngineAdapterIndex(Want);
				L->Control->appLinkVersion = blf::kLinkVersion;
				L->Control->appResult = blf::APP_WRONG_ADAPTER;
				UE_LOG(LogBveLink, Error, TEXT("this application's device is on another graphics adapter (LUID %08X:%08X, %s) than BVE's shared pictures (LUID %08X:%08X; here -gpupreference=2 -graphicsadapter=%d)"),
					(uint32)(Got >> 32), (uint32)Got, *GRHIAdapterName, (uint32)(Want >> 32), (uint32)Want, L->Control->appAdapterIndex);
				if (OutExitCode)
				{
					*OutExitCode = blf::kExitWrongAdapter;
				}
				return nullptr;
			}
		}
	}
	L->Control->appLinkVersion = blf::kLinkVersion;
	L->Control->appResult = blf::APP_LINKED;
	L->BveProcess = ::OpenProcess(SYNCHRONIZE, 0, BvePid);
	{
		const FString EventName = FString::Printf(TEXT("BveLightUE.%u.frameEvent"), BvePid);
		L->FrameEvent = ::OpenEventW(SYNCHRONIZE, 0, *EventName);  // an older DLL has none: polling then
	}
	L->ReadPos = L->Control->resRead;
	UE_LOG(LogBveLink, Display, TEXT("linked to BVE process %u (%ux%u)"), BvePid, L->Control->width, L->Control->height);
	return L;
}

FBveLink::~FBveLink()
{
	if (BackBufferHandle.IsValid() && FSlateApplication::IsInitialized())
	{
		FSlateApplication::Get().GetRenderer()->OnBackBufferReadyToPresent().Remove(BackBufferHandle);
	}
	FBveLink* Self = this;
	ENQUEUE_RENDER_COMMAND(BveForgetLink)([Self](FRHICommandListImmediate&) { if (RT_Active == Self) RT_Active = nullptr; });
	FlushRenderingCommands();
	RT_Images.Reset();
	if (Fence)
	{
		((ID3D12Fence*)Fence)->Release();
	}
	if (PanelFence)
	{
		((ID3D12Fence*)PanelFence)->Release();
	}
	if (Control) ::UnmapViewOfFile(Control);
	if (Res) ::UnmapViewOfFile(Res);
	if (Frames) ::UnmapViewOfFile(Frames);
	for (void* H : {CtrlMap, ResMap, FrameMap, BveProcess, FrameEvent})
	{
		if (H) ::CloseHandle(H);
	}
}

bool FBveLink::ShouldExit() const
{
	if (Control->quit)
	{
		return true;
	}
	return BveProcess && ::WaitForSingleObject(BveProcess, 0) == WAIT_OBJECT_0;
}

bool FBveLink::PeekRecord(const blf::RecordHeader*& Rec, const uint8*& Body)
{
	for (;;)
	{
		const uint64 Write = Control->resWrite;
		if (ReadPos >= Write)
		{
			return false;
		}
		const uint64 Off = ReadPos % Control->resCapacity;
		Rec = (const blf::RecordHeader*)(Res + Off);
		Body = Res + Off + sizeof(blf::RecordHeader);
		if (Rec->type != blf::REC_PAD)
		{
			return true;
		}
		ConsumeRecord();
	}
}

void FBveLink::ConsumeRecord()
{
	const blf::RecordHeader* Rec = (const blf::RecordHeader*)(Res + ReadPos % Control->resCapacity);
	ReadPos += (sizeof(blf::RecordHeader) + Rec->bytes + 7) & ~7ull;
	Control->resRead = ReadPos;
}

void FBveLink::WaitForFrame(uint32 Seq, double MaxSeconds) const
{
	// Sleeps on the event the DLL sets after every frame (2026-12-01): the old poll (SleepNoStats of
	// 0.2 ms is a SwitchToThread, so a busy spin) took a whole core while BVE was working, and that
	// core's traffic pushed BVE's data out of the shared L3 cache (BVE 0.4-0.6 ms a frame slower).
	// The event is auto-reset: one left set by a frame that came while nobody waited only makes the
	// loop look at frameSeq once more.
	const double End = FPlatformTime::Seconds() + MaxSeconds;
	while (Control->frameSeq == Seq && !Control->quit)
	{
		const double Left = End - FPlatformTime::Seconds();
		if (Left <= 0.0)
		{
			break;
		}
		if (FrameEvent)
		{
			::WaitForSingleObject(FrameEvent, (DWORD)FMath::Clamp(FMath::CeilToInt(Left * 1000.0), 1, 100));
		}
		else
		{
			FPlatformProcess::SleepNoStats(0.0002f);
		}
	}
}

bool FBveLink::ReadLatestFrame(TArray<uint8>& Out, uint32& InOutSeq)
{
	for (int32 Try = 0; Try < 3; ++Try)
	{
		// Sequence lock with the DLL (uelink.cpp finishFrame): the sequence numbers are read through
		// volatile with acquire fences, so the second read is a real read after the copy.
		const uint32 Seq = *(const volatile uint32*)&Control->frameSeq;
		if (Seq == 0 || Seq == InOutSeq)
		{
			return false;
		}
		const blf::FrameSlot* Slot = (const blf::FrameSlot*)(Frames + (uint64)(Seq % blf::kFrameSlots) * Control->frameSlotBytes);
		const volatile uint32& SlotSeq = Slot->seq;
		const uint32 First = SlotSeq;
		std::atomic_thread_fence(std::memory_order_acquire);
		const uint32 Bytes = Slot->bytes;
		if (First != Seq || Bytes < sizeof(blf::Frame) || Bytes > Control->frameSlotBytes - sizeof(blf::FrameSlot))
		{
			continue;
		}
		Out.SetNumUninitialized(Bytes, EAllowShrinking::No);
		FMemory::Memcpy(Out.GetData(), Slot + 1, Bytes);
		std::atomic_thread_fence(std::memory_order_acquire);
		if (SlotSeq == Seq)  // not overwritten while copying
		{
			InOutSeq = Seq;
			return true;
		}
	}
	return false;
}

// ---------------------------------------------------------------- images

bool FBveLink::OpenImages()
{
	ID3D12DynamicRHI* D3D = GetID3D12DynamicRHI();
	ID3D12Device* Device = D3D ? D3D->RHIGetDevice(0) : nullptr;
	if (!Device)
	{
		return false;
	}
	// tried again every tick until it works: the warning once per generation of the images
	static uint32 WarnedGeneration = MAX_uint32;
	const uint32 TryGeneration = Control->imageGeneration;
	auto OpenShared = [&](const FString& Name, REFIID Iid, void** Out) -> bool
	{
		HANDLE H = nullptr;
		HRESULT Hr = Device->OpenSharedHandleByName(*Name, GENERIC_ALL, &H);
		if (SUCCEEDED(Hr))
		{
			Hr = Device->OpenSharedHandle(H, Iid, Out);
			::CloseHandle(H);
		}
		if (FAILED(Hr) && WarnedGeneration != TryGeneration)
		{
			WarnedGeneration = TryGeneration;
			UE_LOG(LogBveLink, Warning, TEXT("cannot open shared object %s (0x%08x) - tried again every frame, no picture reaches BVE meanwhile"), *Name, (uint32)Hr);
		}
		return SUCCEEDED(Hr);
	};
	if (!Fence && !OpenShared(FString::Printf(TEXT("BveLightUE.%u.fence"), Pid), IID_PPV_ARGS((ID3D12Fence**)&Fence)))
	{
		return false;
	}
	const uint32 Generation = Control->imageGeneration;
	TSharedPtr<FImages, ESPMode::ThreadSafe> New = MakeShared<FImages, ESPMode::ThreadSafe>();
	New->Generation = Generation;
	New->Size = FIntPoint(Control->width, Control->height);
	for (uint32 I = 0; I < blf::kImageCount; ++I)
	{
		ID3D12Resource* Resource = nullptr;
		if (!OpenShared(FString::Printf(TEXT("BveLightUE.%u.img%u.%u"), Pid, Generation, I), IID_PPV_ARGS(&Resource)))
		{
			return false;
		}
		New->Textures[I] = D3D->RHICreateTexture2DFromResource(PF_B8G8R8A8, ETextureCreateFlags::RenderTargetable,
			FClearValueBinding::None, Resource);
		Resource->Release();
	}
	// Frame generation and the rain on the glass on the BVE side: the depth of each picture goes to textures
	// of its own; for frame generation alone (Control::motionWanted) the object motion as well.
	// Without them everything else works as before, so a failure here is not fatal.
	if (Control->depthWanted)
	{
		New->bDepth = true;
		New->bMotion = Control->motionWanted != 0;
		for (uint32 I = 0; I < blf::kImageCount && New->bDepth; ++I)
		{
			ID3D12Resource* Resource = nullptr;
			if (!OpenShared(FString::Printf(TEXT("BveLightUE.%u.depth%u.%u"), Pid, Generation, I), IID_PPV_ARGS(&Resource)))
			{
				New->bDepth = false;
				break;
			}
			New->Depth[I] = D3D->RHICreateTexture2DFromResource(PF_R32_FLOAT, ETextureCreateFlags::RenderTargetable,
				FClearValueBinding::None, Resource);
			Resource->Release();
			if (!New->bMotion)
			{
				continue;
			}
			// the object motion of the same picture (blformat.h ImageCamera::motionFromSeq): BVE makes the two
			// together when it wants both, and takes neither without the other
			Resource = nullptr;
			if (!OpenShared(FString::Printf(TEXT("BveLightUE.%u.motion%u.%u"), Pid, Generation, I), IID_PPV_ARGS(&Resource)))
			{
				New->bDepth = false;
				break;
			}
			New->Motion[I] = D3D->RHICreateTexture2DFromResource(PF_G16R16F, ETextureCreateFlags::RenderTargetable,
				FClearValueBinding::None, Resource);
			Resource->Release();
		}
	}
	New->bMotion = New->bMotion && New->bDepth;
	// The cab panel for the headset (docs/VR.md): pictures BVE draws for this application. Without
	// them the headset simply has no panel, so a failure here is not fatal either.
	if (Control->panelWanted)
	{
		if (!PanelFence)
		{
			OpenShared(FString::Printf(TEXT("BveLightUE.%u.panelfence"), Pid), IID_PPV_ARGS((ID3D12Fence**)&PanelFence));
		}
		New->bPanel = PanelFence != nullptr;
		for (uint32 I = 0; I < blf::kImageCount && New->bPanel; ++I)
		{
			ID3D12Resource* Resource = nullptr;
			if (!OpenShared(FString::Printf(TEXT("BveLightUE.%u.panel%u.%u"), Pid, Generation, I), IID_PPV_ARGS(&Resource)))
			{
				New->bPanel = false;
				break;
			}
			New->Panel[I] = D3D->RHICreateTexture2DFromResource(PF_B8G8R8A8, ETextureCreateFlags::RenderTargetable,
				FClearValueBinding::None, Resource);
			Resource->Release();
		}
	}
	// What was read belongs to one generation only if BVE has not begun the next meanwhile: it sets
	// imageGeneration to 0 before it changes depthWanted / motionWanted and to the new number when the new
	// textures are there (UeLink::createImages), so the same number after the flags were read says they are
	// this generation's. Else nothing is taken: tried again in the next tick.
	FPlatformMisc::MemoryBarrier();
	if (Control->imageGeneration != Generation)
	{
		return false;
	}
	OpenedGeneration = Generation;
	// The panel picture's own size (blformat.h panelWidth / panelHeight): drawn at the headset's
	// resolution, not the BVE window's, so it is not New->Size in general.
	OpenedPanelSize = New->bPanel ? FIntPoint((int32)Control->panelWidth, (int32)Control->panelHeight)
	                              : FIntPoint::ZeroValue;
	PanelCopiedSeq = 0;
	// The shared fence lives as long as BVE: when this is a new start of the application (a setting
	// that needs one, or the last one ended), it stands at what the last one signalled. Counting on
	// from there keeps every image's value above it - from 1 it would count as finished at once.
	const uint64 FenceStart = ((ID3D12Fence*)Fence)->GetCompletedValue();
	ENQUEUE_RENDER_COMMAND(BveSetImages)([this, New, FenceStart](FRHICommandListImmediate&)
	{
		RT_Images = New;
		RT_Active = this;
		RT_FenceValue = FMath::Max(RT_FenceValue, FenceStart);
	});
	// (New is the render thread's from here on: read only)
	UE_LOG(LogBveLink, Display, TEXT("shared images opened: generation %u, %dx%d%s%s"), Generation, New->Size.X, New->Size.Y,
		New->bMotion ? TEXT(", with depth and object motion") : New->bDepth ? TEXT(", with depth") : TEXT(""),
		New->bPanel ? *FString::Printf(TEXT(", with the cab panel (%dx%d)"), OpenedPanelSize.X, OpenedPanelSize.Y)
		            : TEXT(""));
	return true;
}

FBveLink* FBveLink::RT_Active = nullptr;

FBveLink* FBveLink::RT_WithDepth()
{
	FBveLink* L = RT_Active;
	return L && L->RT_Images.IsValid() && L->RT_Images->bDepth && L->RT_FrameSeq != 0 ? L : nullptr;
}

// Render thread, inside the frame whose picture OnBackBufferReady() hands over next: the depth goes
// to the depth texture of the image index that picture will use, the object motion to the motion
// texture, the camera next to them. BVE pairs them by the frame number, so a frame that ends up
// without a picture does no harm.
void FBveLink::RT_CaptureDepth(FRDGBuilder& GraphBuilder, const FSceneView& View, FRDGTextureRef SceneDepth, FRDGTextureRef SceneVelocity,
	const FIntRect& Rect)
{
	// The engine's velocity leads back to the frame this view drew before this one. Its BVE frame is kept
	// from call to call, with the engine's frame count: only when this call is of the very next engine
	// frame was that frame really the previous one (the calls stop while BVE wants no depth). No such
	// frame, the same BVE frame drawn again, or a frame the engine does not connect this one to (a camera
	// cut: a jump, a new world): 0, and BVE uses no object motion for this picture.
	const uint64 Frame = GFrameCounterRenderThread;
	const bool bConnected = RT_MotionSeq != 0 && Frame == RT_MotionFrame + 1 && !View.bCameraCut && SceneVelocity;
	const uint32 ConnectedSeq = bConnected && RT_MotionSeq != RT_FrameSeq ? RT_MotionSeq : 0;
	RT_MotionSeq = RT_FrameSeq;
	RT_MotionFrame = Frame;
	TSharedPtr<FImages, ESPMode::ThreadSafe> Images = RT_Images;
	if (!Images.IsValid() || !Images->bDepth || !SceneDepth || Rect.Width() <= 0 || Rect.Height() <= 0 || RT_FrameSeq == 0)
	{
		return;
	}
	// (BVE asked for the depth alone - the rain on the glass without frame generation: no object motion)
	const uint32 MotionFromSeq = Images->bMotion ? ConnectedSeq : 0;
	const uint32 Index = RT_Next;
	blf::ImageCamera& Cam = Control->cams[Index];
	Cam.frameSeq = 0;  // BVE may be reading the old one: invalid while rewritten
	FPlatformMisc::MemoryBarrier();
	const FMatrix& V = View.ViewMatrices.GetWorldToView();
	const FMatrix& P = View.ViewMatrices.GetViewToClipNoAA();
	for (int32 R = 0; R < 4; ++R)
	{
		for (int32 C = 0; C < 4; ++C)
		{
			Cam.view[R * 4 + C] = V.M[R][C];
			Cam.proj[R * 4 + C] = P.M[R][C];
		}
	}
	Cam.hasDepth = 1;
	Cam.motionFromSeq = MotionFromSeq;
	FPlatformMisc::MemoryBarrier();
	Cam.frameSeq = RT_FrameSeq;
	static int32 Logged = 0;
	if (Logged < 3)
	{
		++Logged;
		UE_LOG(LogBveLink, Display, TEXT("depth of frame %u to image %u (scene rectangle %d,%d %dx%d -> %dx%d)"), RT_FrameSeq, Index,
			Rect.Min.X, Rect.Min.Y, Rect.Width(), Rect.Height(), Images->Size.X, Images->Size.Y);
	}

	// point sampling: depth must not be blended across edges
	FRDGTextureRef Out = GraphBuilder.RegisterExternalTexture(CreateRenderTarget(Images->Depth[Index], TEXT("BveSharedDepth")));
	AddDrawTexturePass(GraphBuilder, FScreenPassViewInfo(View), SceneDepth, Out, Rect.Min, Rect.Size(),
		FIntPoint::ZeroValue, Images->Size, TStaticSamplerState<SF_Point>::GetRHI());

	// What moved by itself (the engine's velocity without the camera's part), for the same pixels. Written
	// only when BVE is told to use it: with motionFromSeq 0 it does not read the texture.
	if (MotionFromSeq != 0)
	{
		FRDGTextureRef Motion = GraphBuilder.RegisterExternalTexture(CreateRenderTarget(Images->Motion[Index], TEXT("BveSharedMotion")));
		BveShaders::AddObjectMotionPass(GraphBuilder, View, SceneDepth, SceneVelocity, Rect, Motion, Images->Size);
	}
}

void FBveLink::TickOutput(uint32 FrameSeq, float FrameMs, float SkyOpen)
{
	Control->ueState = 1;
	Control->skyOpen = SkyOpen;
	++Control->ueFrames;
	Control->ueFrameMs = FrameMs;
	Control->ueFrameSeq = FrameSeq;

	// follow BVE's back buffer size
	const FIntPoint Want(Control->width, Control->height);
	if (Want != RequestedSize && Want.X > 0 && Want.Y > 0 && GEngine)
	{
		RequestedSize = Want;
		GEngine->Exec(nullptr, *FString::Printf(TEXT("r.SetRes %dx%dw"), Want.X, Want.Y));
	}
	if (Control->imageGeneration != OpenedGeneration && Control->imageGeneration != 0)
	{
		OpenImages();
	}
	if (!BackBufferHandle.IsValid() && FSlateApplication::IsInitialized())
	{
		BackBufferHandle = FSlateApplication::Get().GetRenderer()->OnBackBufferReadyToPresent().AddRaw(this, &FBveLink::OnBackBufferReady);
	}
	ENQUEUE_RENDER_COMMAND(BveFrameSeq)([this, FrameSeq](FRHICommandListImmediate&) { RT_FrameSeq = FrameSeq; });
}

FIntPoint FBveLink::PanelSize() const
{
	return OpenedPanelSize;
}

void FBveLink::CopyLatestPanel(UTexture2D* Dest)
{
	if (!Dest || !Control || !PanelFence || OpenedPanelSize == FIntPoint::ZeroValue)
	{
		return;
	}
	// The newest announced picture that is complete. The announcement is read fence-first like
	// BVE reads images[] (uelink.cpp latestImage): a fence value of MAX_uint64 is one being rewritten.
	const uint64 Completed = ((ID3D12Fence*)PanelFence)->GetCompletedValue();
	uint32 BestIndex = MAX_uint32;
	uint32 BestSeq = PanelCopiedSeq;
	for (uint32 I = 0; I < blf::kImageCount; ++I)
	{
		const volatile blf::ImageInfo& Info = Control->panels[I];
		const uint64 Value = Info.fenceValue;
		if (Value == MAX_uint64 || Value > Completed || Info.generation != OpenedGeneration)
		{
			continue;
		}
		if (Info.frameSeq > BestSeq)
		{
			BestSeq = Info.frameSeq;
			BestIndex = I;
		}
	}
	if (BestIndex == MAX_uint32)
	{
		return;
	}
	PanelCopiedSeq = BestSeq;
	// The shared textures are the render thread's (RT_Images); the copy is enqueued there. Dest is
	// held by the caller (BveVr) for as long as copies may be in flight.
	ENQUEUE_RENDER_COMMAND(BveCopyPanel)([this, BestIndex, Dest](FRHICommandListImmediate& RHICmdList)
	{
		TSharedPtr<FImages, ESPMode::ThreadSafe> Images = RT_Images;
		if (!Images.IsValid() || !Images->bPanel || !Dest->GetResource())
		{
			return;
		}
		FRHITexture* Src = Images->Panel[BestIndex].GetReference();
		FRHITexture* Dst = Dest->GetResource()->GetTexture2DRHI();
		if (Src && Dst && Src->GetSizeXY() == Dst->GetSizeXY())
		{
			TransitionAndCopyTexture(RHICmdList, Src, Dst, FRHICopyTextureInfo());
		}
	});
}

// Render thread, right before the application presents: copy the finished picture to the next
// shared texture and signal the shared fence behind the copy.
void FBveLink::OnBackBufferReady(SWindow& Window, ISlateViewportProvider& Provider)
{
	FRHITexture* BackBuffer = Provider.GetBackBufferResource();
	TSharedPtr<FImages, ESPMode::ThreadSafe> Images = RT_Images;
	if (!BackBuffer || !Images.IsValid() || !Fence || RT_FrameSeq == 0)
	{
		return;
	}
	if (BackBuffer->GetSizeXY() != Images->Size || BackBuffer->GetFormat() != PF_B8G8R8A8)
	{
		static bool bWarned = false;
		if (!bWarned)
		{
			bWarned = true;
			UE_LOG(LogBveLink, Warning, TEXT("back buffer %dx%d format %d does not match the shared images %dx%d"),
				BackBuffer->GetSizeXY().X, BackBuffer->GetSizeXY().Y, (int32)BackBuffer->GetFormat(), Images->Size.X, Images->Size.Y);
		}
		return;
	}
	FRHICommandListImmediate& RHICmdList = FRHICommandListExecutor::GetImmediateCommandList();
	const uint32 Index = RT_Next;
	RT_Next = (RT_Next + 1) % blf::kImageCount;
	// (TransitionAndCopyTexture leaves both textures readable; Slate makes the back buffer presentable
	// itself right after this delegate - SlateRHIRenderer.cpp - so no transition of our own here.)
	TransitionAndCopyTexture(RHICmdList, BackBuffer, Images->Textures[Index], FRHICopyTextureInfo());
	const uint64 Value = ++RT_FenceValue;
	// BVE reads the fence value before and after the rest (uelink.cpp latestImage): the stores must
	// reach memory in this order.
	volatile blf::ImageInfo& Info = Control->images[Index];
	Info.fenceValue = MAX_uint64;  // not valid while it is being rewritten
	std::atomic_thread_fence(std::memory_order_release);
	Info.frameSeq = RT_FrameSeq;
	Info.generation = Images->Generation;
	std::atomic_thread_fence(std::memory_order_release);
	// The fence is signalled by the RHI when it translates the commands, behind the copy; the
	// image is announced to BVE only then.
	blf::Control* Ctrl = Control;
	ID3D12Fence* SharedFence = (ID3D12Fence*)Fence;
	RHICmdList.EnqueueLambda([Ctrl, SharedFence, Index, Value](FRHICommandListImmediate& ExecutingCmdList)
	{
		GetID3D12DynamicRHI()->RHISignalManualFence(ExecutingCmdList, SharedFence, Value);
		*(volatile uint64*)&Ctrl->images[Index].fenceValue = Value;
	});
}
