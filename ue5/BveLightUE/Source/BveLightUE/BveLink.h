// Live link to BVE (docs/U1_DESIGN.md, phase U1-2): shared memory in, images out.
#pragma once

#include "CoreMinimal.h"
#include "RHIFwd.h"
#include "RenderGraphFwd.h"
#include "SceneViewExtension.h"

#include "blformat.h"

#include <atomic>

class SWindow;
class ISlateViewportProvider;

/** Replaces the projection of the game view by BVE's (which is off-centre). */
class FBveViewExtension : public FSceneViewExtensionBase
{
public:
	FBveViewExtension(const FAutoRegister& AutoRegister) : FSceneViewExtensionBase(AutoRegister) {}

	virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override {}
	virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override;
	virtual void BeginRenderViewFamily(FSceneViewFamily& InViewFamily) override {}
	virtual void SetupViewProjectionMatrix(FSceneViewProjectionData& InOutProjectionData) override;
	// Frame generation and the rain on the glass on the BVE side (docs/FRAMEGEN.md, blformat.h Control::depthWanted):
	// the scene depth of every frame is copied to the shared depth textures, before depth of field (still at the
	// render resolution).
	virtual void SubscribeToPostProcessingPass(EPostProcessingPass Pass, const FSceneView& InView,
		FPostProcessingPassDelegateArray& InOutPassCallbacks, bool bIsPassEnabled) override;
	virtual void PostRenderBasePassDeferred_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView,
		const FRenderTargetBindingSlots& RenderTargets, TRDGUniformBufferRef<FSceneTextureUniformParameters> SceneTextures) override;
	virtual void PreRenderViewFamily_RenderThread(FRDGBuilder& GraphBuilder, FSceneViewFamily& InViewFamily) override;
	// Reads the engine's exposure read-back for the game thread (GetExposureSample).
	virtual void PostRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView) override;

	/** BVE projection matrix (row-major, Direct3D 9). Game thread. */
	void SetBveProjection(const float* Proj);

	/** One read-back of the engine's exposure: both values come from the same GPU read-back. */
	struct FExposureSample
	{
		/** Average scene luminance the engine's exposure metering read a few frames ago (0 = none yet). */
		float MeteredLuminance = 0.f;
		/** The scale the engine's exposure put on that frame's picture (0 = none yet). */
		float ExposureScale = 0.f;
	};
	/** The newest exposure read-back, as one pair. Any thread (the game thread reads it). */
	FExposureSample GetExposureSample() const;

	/** Frames that are still to be marked as camera cuts (a jump: the exposure and the histories start anew). */
	int32 CutFrames = 0;

private:
	bool bValid = false;
	FMatrix Projection = FMatrix::Identity;
	// The renderer writes both values on the render thread, in the frame's post-processing
	// (FEyeAdaptationManager::UpdateLastExposureFromBuffer). They are read there too and handed to the
	// game thread as one 64-bit word - scale in the low half, luminance in the high half, as float bits -
	// so the game thread never sees a half-written value or a metering and an exposure of different frames.
	std::atomic<uint64> ExposurePair{0};
};

/** The shared-memory blocks and shared Direct3D 12 objects created by BVE. */
class FBveLink
{
public:
	/** Null when it cannot link; *OutExitCode then gets the exit code that tells BVE why, when there is one
	 *  (blf::kExitLinkVersion: another link version, blf::kExitWrongAdapter: this device is on another graphics
	 *  adapter than BVE's shared objects), and is left alone otherwise. */
	static TUniquePtr<FBveLink> Open(uint32 BvePid, int32* OutExitCode = nullptr);
	~FBveLink();

	/** BVE asked the application to exit, or is gone. */
	bool ShouldExit() const;

	/** Next unread record of the resource stream, or false. Call ConsumeRecord() when done with it. */
	bool PeekRecord(const blf::RecordHeader*& Rec, const uint8*& Body);
	void ConsumeRecord();

	// Waits until BVE has sent a frame newer than Seq (or the time is up). Keeps the application in
	// step with BVE: one picture per BVE frame instead of drawing the same frame several times.
	void WaitForFrame(uint32 Seq, double MaxSeconds) const;
	/** Copies the newest frame (a blf::Frame and its instances) if it is newer than InOutSeq. */
	bool ReadLatestFrame(TArray<uint8>& Out, uint32& InOutSeq);

	/** Game thread, once per tick: follows size changes and tells the render thread which BVE frame is being drawn. */
	void TickOutput(uint32 FrameSeq, float FrameMs, float SkyOpen);

	/** The cab panel for the headset (docs/VR.md): BVE shares panel pictures while panelWanted.
	 *  Game thread: the size of the panel pictures now open, or ZeroValue while none are. */
	FIntPoint PanelSize() const;
	/** Game thread: if a panel picture newer than the last copied one is complete (its panel fence
	 *  reached), enqueue its copy into Dest (a PF_B8G8R8A8 texture of PanelSize()) on the render
	 *  thread. A picture still being drawn is left for a later tick - the panel lags a frame at
	 *  most, and nothing stalls. */
	void CopyLatestPanel(class UTexture2D* Dest);

	blf::Control* Control = nullptr;

	/** Render thread: the link whose shared depth textures are open (frame generation, the rain on the glass), or null. */
	static FBveLink* RT_WithDepth();
	/** Render thread: copies the scene depth (its view rectangle) and the camera of this frame for BVE. */
	void RT_CaptureDepth(FRDGBuilder& GraphBuilder, const FSceneView& View, FRDGTextureRef SceneDepth, FRDGTextureRef SceneVelocity,
		const FIntRect& Rect);

private:
	FBveLink() = default;
	bool OpenImages();
	static FBveLink* RT_Active;
	void OnBackBufferReady(SWindow& Window, ISlateViewportProvider& Provider);

	uint32 Pid = 0;
	void* BveProcess = nullptr;
	void* FrameEvent = nullptr;  // set by the DLL after every frame (WaitForFrame)
	void* CtrlMap = nullptr;
	void* ResMap = nullptr;
	void* FrameMap = nullptr;
	uint8* Res = nullptr;
	uint8* Frames = nullptr;
	uint64 ReadPos = 0;

	// images (the render thread owns Images / Fence / RT_* after they are handed over)
	struct FImages
	{
		uint32 Generation = 0;
		FIntPoint Size = FIntPoint::ZeroValue;
		FTextureRHIRef Textures[blf::kImageCount];
		FTextureRHIRef Depth[blf::kImageCount];  // only when BVE asked for the depth (Control::depthWanted)
		FTextureRHIRef Motion[blf::kImageCount];  // the object motion next to it, only when BVE asked for that too (Control::motionWanted)
		FTextureRHIRef Panel[blf::kImageCount];   // the cab panel, only while BVE shares it (Control::panelWanted, docs/VR.md)
		bool bDepth = false;
		bool bMotion = false;
		bool bPanel = false;
	};
	TSharedPtr<FImages, ESPMode::ThreadSafe> RT_Images;
	void* Fence = nullptr;       // ID3D12Fence
	void* PanelFence = nullptr;  // ID3D12Fence, signalled by BVE behind each panel picture
	uint32 PanelCopiedSeq = 0;   // BVE frame of the panel picture last copied (game thread)
	FIntPoint OpenedPanelSize = FIntPoint::ZeroValue;  // of the generation opened last (game thread)
	uint64 RT_FenceValue = 0;
	uint32 RT_FrameSeq = 0;
	uint32 RT_MotionSeq = 0;  // the BVE frame of the view's previous frame, the one the engine's velocity leads back to
	uint64 RT_MotionFrame = 0;  // the engine's count of that frame (GFrameCounterRenderThread)
	uint32 RT_Next = 0;
	uint32 OpenedGeneration = 0;
	FIntPoint RequestedSize = FIntPoint::ZeroValue;
	FDelegateHandle BackBufferHandle;
};
