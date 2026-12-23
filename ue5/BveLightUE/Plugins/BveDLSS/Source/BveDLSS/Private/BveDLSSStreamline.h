// The calls into NVIDIA Streamline, kept apart from the engine code: only this file's .cpp sees the
// Streamline headers (and windows.h through sl_security.h).
#pragma once

#include "CoreMinimal.h"

struct ID3D12Device;
struct ID3D12Resource;
struct ID3D12GraphicsCommandList;

namespace BveStreamline
{
	// sl::DLSSMode, in the same order
	enum class EMode : uint32
	{
		Off = 0,
		MaxPerformance = 1,
		Balanced = 2,
		MaxQuality = 3,
		UltraPerformance = 4,
		UltraQuality = 5,
		DLAA = 6,
	};

	// One frame's DLSS work. Matrices are row-major with row vectors (the engine's and Streamline's
	// convention), without the jitter.
	struct FFrame
	{
		ID3D12GraphicsCommandList* CommandList = nullptr;
		// render size: colour (pre-exposed, linear), device depth (reversed), motion (UV of the previous
		// frame minus UV of this one); window size: the output
		ID3D12Resource* Color = nullptr;
		ID3D12Resource* Depth = nullptr;
		ID3D12Resource* Motion = nullptr;
		ID3D12Resource* Output = nullptr;
		uint32 InputState = 0;   // D3D12_RESOURCE_STATES of the three inputs when DLSS runs
		uint32 OutputState = 0;  // ... and of the output
		FIntPoint InputSize = FIntPoint::ZeroValue;
		FIntPoint OutputSize = FIntPoint::ZeroValue;
		// Which Streamline viewport this is: 0 for the mono view / left eye, 1 for the right eye
		// (VR, docs/VR.md). Each eye keeps its own DLSS history in its own viewport; the two eyes
		// of one frame share the frame token (FrameIndex, the engine's frame counter).
		uint32 Viewport = 0;
		uint32 FrameIndex = 0;  // 0: count up here (one Evaluate per frame)
		EMode Mode = EMode::Off;
		float PreExposure = 1.f;
		bool bReset = false;
		FVector2f Jitter = FVector2f::ZeroVector;  // pixels, as the engine jittered the projection
		float ViewToClip[16] = {};
		float ClipToView[16] = {};
		float ClipToPrevClip[16] = {};
		float PrevClipToClip[16] = {};
		FVector3f CameraPos = FVector3f::ZeroVector;
		FVector3f CameraUp = FVector3f::ZeroVector;
		FVector3f CameraRight = FVector3f::ZeroVector;
		FVector3f CameraFwd = FVector3f::ZeroVector;
		float Near = 1.f;
		float Far = 1.e6f;
		float FovY = 1.f;    // radians
		float Aspect = 1.f;  // width / height
	};

	// Game thread, before the engine makes its Direct3D 12 device (PostConfigInit). Dir: the folder with
	// sl.interposer.dll and the rest. False (and nothing loaded) when a file is missing or not signed.
	bool Load(const FString& Dir, FString& OutWhy);
	bool IsLoaded();
	// After the engine made its device: true when DLSS super resolution can run on it
	bool SetDevice(ID3D12Device* Device, const void* AdapterLuid, uint32 LuidBytes, FString& OutWhy);
	bool IsSupported();
	// The render sizes DLSS takes in a mode for this output size (any thread, after SetDevice)
	bool GetRange(EMode Mode, FIntPoint Output, FIntPoint& OutMin, FIntPoint& OutMax, FIntPoint& OutOptimal);
	// RHI thread, on the engine's graphics command list (pending barriers flushed). False when Streamline
	// refused the frame (logged, not every frame).
	bool Evaluate(const FFrame& Frame);
	// RHI thread, once per frame after Evaluate: Streamline's end of frame (its Present hooks: frame
	// count, freeing what is no longer used), which a swap chain's Present would otherwise run.
	// With two eyes Evaluate is called twice for one frame; EndFrame is then deferred until the
	// next frame's first Evaluate (or Shutdown), so it still runs once per frame.
	void EndFrame();
	// Graphics memory DLSS holds for the viewport (0 when not known)
	uint64 EstimatedVramBytes();
	// Frees DLSS's memory for the viewport (while off for a while)
	void FreeResources();
	// Before the engine ends its device
	void Shutdown();
	// "Streamline 2.14.16, sl.dlss 2.14.16, NGX 310.x" (after SetDevice), for the log
	FString Versions();
}
