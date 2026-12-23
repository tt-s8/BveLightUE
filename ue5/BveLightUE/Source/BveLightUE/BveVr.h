// VR display (docs/VR.md, phase 1 of the VR fork): the scenery in a headset through OpenXR,
// with head tracking around the driver's eye point. The cab panel stays on the monitor for now.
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

struct FBveFeatureState;

namespace BveVr
{
	/** -BveVR was given at the start. (Changing it while BVE runs asks for a new start of the
	 *  application, BveSettings.cpp: it is not one of the live settings.) */
	bool Enabled();

	/** Once, at the end of SetupEnvironment (with the other features): enables the HMD, sets the
	 *  tracking origin to the eye, locks the camera to the HMD and moves what hangs on the camera
	 *  component (the headlight) to the camera actor, so it does not follow the head. */
	void Setup(FBveFeatureState& State);

	/** Every frame (after the other features): retries enabling the HMD while it is not up yet
	 *  (the headset may connect after the application starts), recentres once when it first comes
	 *  up, and recentres on F12. The key is polled with GetAsyncKeyState because the focus is on
	 *  the BVE window, not on this application's window. */
	void Tick(const FBveFeatureState& State);
}
