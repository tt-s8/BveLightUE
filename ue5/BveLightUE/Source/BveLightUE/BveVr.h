// VR display (docs/VR.md, phases 1-2 of the VR fork): the scenery in a headset through OpenXR,
// with head tracking around the driver's eye point, and the cab panel on a board in front of the
// eye point (phase 2: BVE draws the panel apart into shared textures, blformat.h panelWanted;
// here it is copied into a texture on a quad attached to the camera actor - the eye point rig,
// not the HMD-locked component, so the panel stays where the cab is while the head moves).
// Phase 2.1 adds the panel shown/hidden toggle (F11 / left grip), contrast compensation for the
// premultiplied panel picture (Tint alpha/gain and a dark backing board), and Quest controller
// driving: the motion controllers are polled through the player controller's input state and
// turned into BVE key presses with SendInput (the focus is on the BVE window).
// Phase 2.2: the toggle cycles cab panel -> instrument HUD (speed, clock, next stop and its
// times, distance to the stop, speed limit; Control::hud from the d3d9 side, drawn as text on a
// canvas board, head-locked on the camera component by default so it keeps a fixed place in
// the view; -BlVrHudHeadLocked=0 puts it back on the eye point rig) -> hidden; the triggers
// are the main driving controls (hold: notches repeat,
// faster the deeper and longer they are held); DLSS super resolution scales both eyes (the
// BveDLSS view extension takes a two-view family, one Streamline viewport per eye).
//
// On only with -BveVR on the command line (the [UE] Args of bvelightue.ini, without
// -RenderOffscreen). Without it nothing here runs and the application behaves as before.
//
// How the pose is composed: BveSceneActor moves the camera actor to the driver's eye point every
// frame, as it always has. With the camera component locked to the HMD (bLockToHmd), the engine
// writes the headset's pose into the component's relative transform
// (UCameraComponent::HandleXRCamera), so the view is the eye point plus the head's movement
// around it, and the stereo projection is the headset's own. The BVE projection
// (FBveViewExtension) and the BVE field of view are not applied in this mode
// (BveSceneActor::ApplyFrameView).
#pragma once

#include "CoreMinimal.h"

#include "BveVr.generated.h"

struct FBveFeatureState;
class UCanvas;

/** Receives UCanvasRenderTarget2D's update delegate for the instrument HUD (it is a dynamic
 *  multicast delegate, so it needs a UFUNCTION on a UObject; the drawing itself is in BveVr.cpp). */
UCLASS()
class UBveVrHudCanvas : public UObject
{
	GENERATED_BODY()

public:
	UFUNCTION()
	void OnHudUpdate(UCanvas* Canvas, int32 Width, int32 Height);
};

namespace BveVr
{
	/** -BveVR was given at the start. (Changing it while BVE runs asks for a new start of the
	 *  application, BveSettings.cpp: it is not one of the live settings.) */
	bool Enabled();

	/** Once, at the end of SetupEnvironment (with the other features): enables the HMD, sets the
	 *  tracking origin to the eye, locks the camera to the HMD, moves what hangs on the camera
	 *  component (the headlight) to the camera actor so it does not follow the head, and puts the
	 *  cab panel's board in front of the eye point (hidden until a panel picture arrives). */
	void Setup(FBveFeatureState& State);

	/** Every frame (after the other features): retries enabling the HMD while it is not up yet
	 *  (the headset may connect after the application starts), recentres once when it first comes
	 *  up, recentres on F12, cycles the board on F11, polls the Quest controllers and sends
	 *  the mapped keys to BVE, and takes the newest panel picture from BVE. The keys are polled
	 *  with GetAsyncKeyState because the focus is on the BVE window, not on this application's. */
	void Tick(const FBveFeatureState& State);
}
